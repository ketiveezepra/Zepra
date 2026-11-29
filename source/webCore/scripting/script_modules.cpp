// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file script_modules.cpp
 * @brief ES modules: <script type="module">, static import/export and import()
 *
 * Each module is fetched once per page (keyed by its URL), compiled with
 * BytecodeGenerator::compileModule into a module function and called with
 * three host values:
 *  - import(specifier): resolves the specifier against the module's URL and
 *    returns the dependency's namespace, evaluating it first if needed;
 *  - export(name, getter): defines `name` on the module's namespace as an
 *    accessor (live bindings); export("*", ns) re-exports ns's names;
 *  - import.meta ({ url, resolve }).
 * A module that is still evaluating (an import cycle) hands out its
 * namespace as it is: the exports are defined before its dependencies run.
 *
 * Fetching is synchronous from the script's point of view: when a module is
 * compiled, the fetches of its dependencies start together, and each import
 * then waits for its own. import() returns a promise of the namespace.
 *
 * Not done: import maps, top-level await, JSON/CSS modules.
 */

#include "scripting/script_context.hpp"
#include "scripting/page_url.hpp"

#include "frontend/parser.hpp"
#include "frontend/source_code.hpp"
#include "frontend/ast.hpp"
#include "bytecode/bytecode_generator.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <chrono>
#include <future>
#include <iostream>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

struct ScriptContext::ModuleRecord {
    enum class State { Evaluating, Evaluated, Errored };
    State state = State::Evaluating;
    Object* ns = nullptr;   // kept alive by moduleStore_
};

namespace {

constexpr int kModuleFetchTimeoutMs = 20000;

bool hasScheme(const std::string& text) {
    size_t colon = text.find(':');
    if (colon == std::string::npos || colon < 2) return false;
    for (size_t i = 0; i < colon; i++) {
        char c = text[i];
        bool ok = std::isalpha(static_cast<unsigned char>(c)) ||
                  (i > 0 && (std::isdigit(static_cast<unsigned char>(c)) || c == '+' || c == '-' || c == '.'));
        if (!ok) return false;
    }
    return true;
}

Value stringValue(const std::string& text) { return Value::string(new String(text)); }

// The module specifiers a module names, in source order
std::vector<std::string> requestedModules(const Frontend::Program* program) {
    std::vector<std::string> specifiers;
    for (const auto& stmt : program->body()) {
        if (stmt->type() == Frontend::NodeType::ImportDeclaration) {
            specifiers.push_back(static_cast<const Frontend::ImportDecl*>(stmt.get())->source());
        } else if (stmt->type() == Frontend::NodeType::ExportDeclaration) {
            const auto* decl = static_cast<const Frontend::ExportDecl*>(stmt.get());
            if (decl->hasSource()) specifiers.push_back(decl->source());
        }
    }
    return specifiers;
}

}  // namespace

// HTML's "resolve a module specifier", without import maps: a URL, or a
// path starting with /, ./ or ../, against the referrer
std::string ScriptContext::resolveModuleSpecifier(const std::string& specifier, const std::string& referrer) {
    bool relative = specifier.rfind("/", 0) == 0 || specifier.rfind("./", 0) == 0 || specifier.rfind("../", 0) == 0;
    if (!relative && !hasScheme(specifier)) {
        throw JSError("TypeError", "Failed to resolve module specifier \"" + specifier +
                                   "\". Relative references must start with either \"/\", \"./\", or \"../\".");
    }
    PageUrl url = PageUrl::resolve(referrer, specifier);
    if (!url.valid) throw JSError("TypeError", "Invalid module URL \"" + specifier + "\"");
    return url.withoutFragment();
}

void ScriptContext::prefetchModule(const std::string& url) {
    if (modules_.count(url) || modulePrefetch_.count(url) || !scriptFetcher_) return;
    auto promise = std::make_shared<std::promise<ScriptFetchResult>>();
    modulePrefetch_[url] = promise->get_future().share();
    std::cout << "[JS] Fetching module: " << url << std::endl;
    scriptFetcher_(url, [promise](ScriptFetchResult result) {
        try {
            promise->set_value(std::move(result));
        } catch (const std::future_error&) {
            // done called twice: the first result stands
        }
    });
}

ScriptFetchResult ScriptContext::fetchModuleSource(const std::string& url) {
    prefetchModule(url);
    ScriptFetchResult result;
    auto it = modulePrefetch_.find(url);
    if (it == modulePrefetch_.end()) {
        result.error = "no network for scripts";
        return result;
    }
    std::shared_future<ScriptFetchResult> pending = it->second;
    modulePrefetch_.erase(it);
    if (pending.wait_for(std::chrono::milliseconds(kModuleFetchTimeoutMs)) != std::future_status::ready) {
        result.error = "timed out";
        return result;
    }
    return pending.get();
}

Value ScriptContext::importModule(const std::string& specifier, const std::string& referrer) {
    std::string url = resolveModuleSpecifier(specifier, referrer);
    auto it = modules_.find(url);
    if (it != modules_.end()) {
        if (it->second->state == ModuleRecord::State::Errored) {
            Value error = moduleStore_ ? moduleStore_->get("error " + url) : Value::undefined();
            throw ThrownException(error);
        }
        return Value::object(it->second->ns);   // evaluated, or evaluating (a cycle)
    }
    ScriptFetchResult fetched = fetchModuleSource(url);
    if (!fetched.ok) {
        std::cerr << "[JS] Failed to load module: " << url
                  << (fetched.error.empty() ? "" : " (" + fetched.error + ")") << std::endl;
        throw JSError("TypeError", "Failed to fetch dynamically imported module: " + url);
    }
    return loadModule(url, url, fetched.body, 1);
}

Value ScriptContext::loadModule(const std::string& key, const std::string& baseUrl, const std::string& source,
                                uint32_t firstLine) {
    if (!vm_) throw JSError("Error", "no script engine");
    if (!moduleStore_) {
        moduleStore_ = new Object();
        vm_->setGlobal(" modules", Value::object(moduleStore_));
    }

    auto record = std::make_shared<ModuleRecord>();
    record->ns = new Object();
    record->ns->setPrototype(nullptr);
    moduleStore_->set(key, Value::object(record->ns));
    modules_[key] = record;
    registerSource(key, source);

    auto fail = [&](const Value& error) {
        record->state = ModuleRecord::State::Errored;
        moduleStore_->set("error " + key, error);
    };

    // Compile: the chunk evaluates to the module function
    auto sourceCode = Frontend::SourceCode::fromString(source, key);
    Frontend::Parser parser(sourceCode.get());
    auto ast = parser.parseProgram();
    if (parser.hasErrors()) {
        Value error = makeScriptError("SyntaxError", parser.errors().front() + " (in module " + key + ")");
        fail(error);
        throw ThrownException(error);
    }
    // The dependencies' fetches start together, before any of them is needed
    for (const auto& specifier : requestedModules(ast.get())) {
        try {
            prefetchModule(resolveModuleSpecifier(specifier, baseUrl));
        } catch (const JSError&) {
            // reported when the import itself resolves it
        }
    }
    Bytecode::BytecodeGenerator generator;
    generator.setSource(key, firstLine);
    auto chunk = generator.compileModule(ast.get());
    if (generator.hasErrors() || !chunk) {
        std::string message = generator.errors().empty() ? "module compilation failed" : generator.errors().front();
        Value error = makeScriptError("SyntaxError", message + " (in module " + key + ")");
        fail(error);
        throw ThrownException(error);
    }
    ExecutionResult compiled = vm_->execute(chunk.get());
    if (compiled.status != ExecutionResult::Status::Success || !compiled.value.isObject()) {
        Value error = makeScriptError("Error", "module instantiation failed: " + compiled.error);
        fail(error);
        throw ThrownException(error);
    }

    Object* ns = record->ns;
    auto* importFn = createNativeFunction("import", [this, baseUrl](Context*, const std::vector<Value>& args) -> Value {
        return importModule(args.empty() ? std::string() : args[0].toString(), baseUrl);
    }, 1);
    auto* exportFn = createNativeFunction("export", [ns](Context*, const std::vector<Value>& args) -> Value {
        if (args.size() < 2) return Value::undefined();
        std::string name = args[0].toString();
        if (name == "*") {
            // export * from: the other module's names, but not its default and
            // not the ones this module exports itself
            if (!args[1].isObject()) return Value::undefined();
            Object* other = args[1].asObject();
            for (const std::string& key : other->getOwnPropertyNames()) {
                if (key == "default" || ns->hasOwnProperty(key)) continue;
                // The other namespace's own getter: the binding stays live
                auto source = other->getOwnPropertyDescriptor(key);
                if (!source) continue;
                PropertyDescriptor desc;
                desc.getter = source->getter;
                desc.value = source->getter.isUndefined() ? source->value : Value::undefined();
                desc.attributes = PropertyAttribute::Enumerable;
                ns->defineProperty(key, desc);
            }
            return Value::undefined();
        }
        PropertyDescriptor desc;
        desc.getter = args[1];
        desc.attributes = PropertyAttribute::Enumerable;
        ns->defineProperty(name, desc);
        return Value::undefined();
    }, 2);
    auto* meta = new Object();
    meta->setPrototype(nullptr);
    meta->set("url", stringValue(key));
    meta->set("resolve", Value::object(createNativeFunction("resolve",
        [this, baseUrl](Context*, const std::vector<Value>& args) -> Value {
            return stringValue(resolveModuleSpecifier(args.empty() ? std::string() : args[0].toString(), baseUrl));
        }, 1)));

    Value thrown;
    bool ok = catchAsValue(vm_, [&] {
        callValue(vm_, compiled.value, Value::undefined(),
                  {Value::object(importFn), Value::object(exportFn), Value::object(meta)});
    }, thrown);
    if (!ok) {
        fail(thrown);
        throw ThrownException(thrown);
    }
    record->state = ModuleRecord::State::Evaluated;
    return Value::object(ns);
}

void ScriptContext::installModuleLoader() {
    if (!vm_) return;
    // import(specifier) in any script: the compiled call passes the calling
    // module's import.meta (undefined in a classic script, whose specifiers
    // resolve against the page)
    auto* dynamicImport = createNativeFunction("import", [this](Context*, const std::vector<Value>& args) -> Value {
        std::string referrer = pageUrl_;
        if (args.size() > 1 && args[1].isObject()) {
            Value url = args[1].asObject()->get("url");
            if (url.isString()) referrer = url.toString();
        }
        Value ns, thrown;
        std::string specifier = args.empty() ? std::string("undefined") : args[0].toString();
        bool ok = catchAsValue(vm_, [&] { ns = importModule(specifier, referrer); }, thrown);
        return Value::object(ok ? Promise::resolved(ns) : Promise::rejected(thrown));
    }, 1);
    vm_->setGlobal(" import()", Value::object(dynamicImport));
}

}  // namespace Zepra::WebCore
