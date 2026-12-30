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
#include "scripting/worker_bindings.hpp"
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

#include <algorithm>
#include <chrono>
#include <future>
#include <iostream>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

struct ScriptContext::ModuleRecord {
    enum class State { Evaluating, Evaluated, Errored };
    State state = State::Evaluating;
    Object* ns = nullptr;   // kept alive by moduleStore_
    /// A module with top-level await: its body's promise (kept alive by
    /// moduleStore_); import() settles once it does
    Promise* evaluation = nullptr;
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

namespace {

// The URL a specifier names by itself ("/x", "./x", "../x" or an absolute
// URL), resolved against `base`; "" for a bare specifier ("react")
std::string urlLikeSpecifier(const std::string& specifier, const std::string& base) {
    bool relative = specifier.rfind("/", 0) == 0 || specifier.rfind("./", 0) == 0 || specifier.rfind("../", 0) == 0;
    if (!relative && !hasScheme(specifier)) return "";
    PageUrl url = PageUrl::resolve(base, specifier);
    return url.valid ? url.href() : "";
}

// An import map entry that applies to `specifier`: the exact key, else the
// longest key ending in "/" that prefixes it (HTML 8.1.5.3 "resolve an
// imports match"). The map is sorted longest key first.
bool importsMatch(const std::string& specifier, const std::vector<std::pair<std::string, std::string>>& map, std::string& out) {
    for (const auto& [key, address] : map) {
        if (key == specifier) { out = address; return true; }
        if (!key.empty() && key.back() == '/' && specifier.size() > key.size() &&
            specifier.compare(0, key.size(), key) == 0) {
            PageUrl url = PageUrl::resolve(address, specifier.substr(key.size()));
            if (!url.valid) return false;
            out = url.href();
            return true;
        }
    }
    return false;
}

}  // namespace

// HTML's "resolve a module specifier": the import maps' scopes for the
// referrer (most specific first), then their top-level imports, then the
// specifier as a URL; a bare specifier nothing maps is a TypeError
std::string ScriptContext::resolveModuleSpecifier(const std::string& specifier, const std::string& referrer) {
    std::string asUrl = urlLikeSpecifier(specifier, referrer);
    const std::string& normalized = asUrl.empty() ? specifier : asUrl;
    std::string mapped;
    for (const auto& [scope, map] : importMapScopes_) {
        if (referrer.compare(0, scope.size(), scope) == 0 && importsMatch(normalized, map, mapped)) {
            return PageUrl::parse(mapped).withoutFragment();
        }
    }
    if (importsMatch(normalized, importMapImports_, mapped)) return PageUrl::parse(mapped).withoutFragment();
    if (!asUrl.empty()) return PageUrl::parse(asUrl).withoutFragment();
    throw JSError("TypeError", "Failed to resolve module specifier \"" + specifier +
                               "\". Relative references must start with either \"/\", \"./\", or \"../\".");
}

// Reads an import map's JSON ({ "imports": {...}, "scopes": { prefix: {...} } }).
// Keys that look like URLs and every address resolve against the page;
// an address that is not a URL is ignored. A later map does not override
// an entry an earlier one made.
void ScriptContext::registerImportMap(const std::string& json) {
    if (!vm_) return;
    Value parsed, thrown;
    bool ok = catchAsValue(vm_, [&] {
        Value jsonObject = vm_->getGlobal("JSON");
        Value parse = jsonObject.isObject() ? jsonObject.asObject()->get("parse") : Value::undefined();
        parsed = callValue(vm_, parse, jsonObject, {stringValue(json)});
    }, thrown);
    if (!ok || !parsed.isObject()) {
        std::cerr << "[JS] Ignored an import map that is not valid JSON" << std::endl;
        return;
    }
    auto readMap = [&](const Value& value, ModuleSpecifierMap& into) {
        if (!value.isObject()) return;
        Object* object = value.asObject();
        for (const std::string& key : object->getOwnPropertyNames()) {
            Value address = object->get(key);
            if (!address.isString() || key.empty()) continue;
            std::string normalizedKey = urlLikeSpecifier(key, baseUrl());
            if (normalizedKey.empty()) normalizedKey = key;
            std::string url = urlLikeSpecifier(address.toString(), baseUrl());
            if (url.empty()) continue;
            if (normalizedKey.back() == '/' && url.back() != '/') continue;   // a prefix needs a prefix
            bool known = false;
            for (const auto& entry : into) known = known || entry.first == normalizedKey;
            if (!known) into.emplace_back(normalizedKey, url);
        }
        std::stable_sort(into.begin(), into.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    };
    Object* root = parsed.asObject();
    readMap(root->get("imports"), importMapImports_);
    Value scopes = root->get("scopes");
    if (scopes.isObject()) {
        for (const std::string& prefix : scopes.asObject()->getOwnPropertyNames()) {
            PageUrl scopeUrl = PageUrl::resolve(baseUrl(), prefix);
            if (!scopeUrl.valid) continue;
            std::string scope = scopeUrl.href();
            auto it = std::find_if(importMapScopes_.begin(), importMapScopes_.end(),
                                   [&](const auto& entry) { return entry.first == scope; });
            if (it == importMapScopes_.end()) {
                importMapScopes_.emplace_back(scope, ModuleSpecifierMap{});
                it = std::prev(importMapScopes_.end());
            }
            readMap(scopes.asObject()->get(prefix), it->second);
        }
        std::stable_sort(importMapScopes_.begin(), importMapScopes_.end(),
                         [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    }
    std::cout << "[JS] Import map: " << importMapImports_.size() << " import(s), "
              << importMapScopes_.size() << " scope(s)" << std::endl;
}

// blob: and data: modules are in memory: nothing is fetched
static bool inMemoryModule(const std::string& url) {
    return url.rfind("blob:", 0) == 0 || url.rfind("data:", 0) == 0;
}

const ScriptFetcher& ScriptContext::moduleFetcherFor(const std::string& url) const {
    const ScriptFetcher& fetcher = credentialedModules_.count(url) ? credentialedModuleFetcher_ : moduleFetcher_;
    return fetcher ? fetcher : scriptFetcher_;
}

void ScriptContext::prefetchModule(const std::string& url, const std::string& referrer) {
    if (inMemoryModule(url)) return;
    if (modules_.count(url) || modulePrefetch_.count(url) || !scriptFetcher_) return;
    if (credentialedModules_.count(referrer)) credentialedModules_.insert(url);
    auto promise = std::make_shared<std::promise<ScriptFetchResult>>();
    modulePrefetch_[url] = promise->get_future().share();
    std::cout << "[JS] Fetching module: " << url << std::endl;
    moduleFetcherFor(url)(url, [promise](ScriptFetchResult result) {
        try {
            promise->set_value(std::move(result));
        } catch (const std::future_error&) {
            // done called twice: the first result stands
        }
    });
}

ScriptFetchResult ScriptContext::fetchModuleSource(const std::string& url, const std::string& referrer) {
    ScriptFetchResult result;
    if (inMemoryModule(url)) {
        std::string mediaType;
        result.ok = readInMemoryUrl(vm_, url, result.body, mediaType);
        if (!result.ok) result.error = "no such blob, or malformed data";
        return result;
    }
    prefetchModule(url, referrer);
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
    ScriptFetchResult fetched = fetchModuleSource(url, referrer);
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
    Frontend::Parser parser(sourceCode.get(), Frontend::Parser::Goal::Module);
    auto ast = parser.parseProgram();
    if (parser.hasErrors()) {
        Value error = makeScriptError("SyntaxError", parser.errors().front() + " (in module " + key + ")");
        fail(error);
        throw ThrownException(error);
    }
    // The dependencies' fetches start together, before any of them is needed
    for (const auto& specifier : requestedModules(ast.get())) {
        try {
            prefetchModule(resolveModuleSpecifier(specifier, baseUrl), baseUrl);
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

    Object* ns = record->ns;   // moduleStore_ keeps it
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

    Value thrown, completion;
    bool ok = catchAsValue(vm_, [&] {
        completion = callValue(vm_, compiled.value, Value::undefined(),
                               {Value::object(importFn), Value::object(exportFn), Value::object(meta)});
    }, thrown);
    if (!ok) {
        fail(thrown);
        throw ThrownException(thrown);
    }
    record->state = ModuleRecord::State::Evaluated;
    if (auto* evaluation = completion.isObject() ? dynamic_cast<Promise*>(completion.asObject()) : nullptr) {
        // Top-level await: the rest of the body runs as its awaits settle
        record->evaluation = evaluation;
        moduleStore_->set("evaluation " + key, completion);
        std::weak_ptr<ModuleRecord> weak = record;
        evaluation->addNativeReactions([](const Value&) {}, [this, weak, key](const Value& reason) {
            if (auto r = weak.lock()) r->state = ModuleRecord::State::Errored;
            if (moduleStore_) moduleStore_->set("error " + key, reason);
            std::string text = reason.toString();
            if (reason.isObject() && !reason.isBigInt()) {
                Value message = Zepra::Runtime::dataPropertyOf(reason, "message");
                Value name = Zepra::Runtime::dataPropertyOf(reason, "name");
                if (message.isString()) text = (name.isString() ? name.toString() + ": " : std::string()) + message.toString();
            }
            reportThrown(text + " (in module " + key + ")", reason, vm_->wasThrownMuted(reason));
        });
    }
    return Value::object(ns);
}

// import() fulfills with the namespace once the module has evaluated:
// after its top-level awaits, if it has any
void ScriptContext::settleWithModule(Object* promiseObject, const std::string& url, const Value& ns) {
    auto* promise = static_cast<Promise*>(promiseObject);
    auto it = modules_.find(url);
    Promise* evaluation = it != modules_.end() ? it->second->evaluation : nullptr;
    if (!evaluation || evaluation->state() == PromiseState::Fulfilled) {
        promise->resolve(ns);
        return;
    }
    if (evaluation->state() == PromiseState::Rejected) {
        promise->reject(evaluation->result());
        return;
    }
    // Kept alive (with the namespace) until the evaluation settles
    std::string keep = "awaiting " + std::to_string(nextDynamicImport_++);
    if (moduleStore_) moduleStore_->set(keep, Value::object(promise));
    evaluation->addNativeReactions(
        [this, promise, ns, keep](const Value&) {
            promise->resolve(ns);
            if (moduleStore_) moduleStore_->deleteProperty(keep);
        },
        [this, promise, keep](const Value& reason) {
            promise->reject(reason);
            if (moduleStore_) moduleStore_->deleteProperty(keep);
        });
}

void ScriptContext::installModuleLoader() {
    if (!vm_) return;
    // import(specifier) in any script: the compiled call passes the calling
    // module's import.meta (undefined in a classic script, whose specifiers
    // resolve against the page). A module not loaded yet is fetched in the
    // background: the promise settles once it arrives (processTimers), so
    // a page's chunks load side by side instead of each one blocking.
    auto* dynamicImport = createNativeFunction("import", [this](Context*, const std::vector<Value>& args) -> Value {
        std::string referrer = baseUrl();
        if (args.size() > 1 && args[1].isObject()) {
            Value url = args[1].asObject()->get("url");
            if (url.isString()) referrer = url.toString();
        }
        std::string specifier = args.empty() ? std::string("undefined") : args[0].toString();
        std::string url;
        Value thrown;
        if (!catchAsValue(vm_, [&] { url = resolveModuleSpecifier(specifier, referrer); }, thrown)) {
            return Value::object(Promise::rejected(thrown));
        }
        if (modules_.count(url) || !scriptFetcher_) {
            Value ns;
            bool ok = catchAsValue(vm_, [&] { ns = importModule(url, url); }, thrown);
            if (!ok) return Value::object(Promise::rejected(thrown));
            auto* settled = new Promise();
            settleWithModule(settled, url, ns);
            return Value::object(settled);
        }
        prefetchModule(url, referrer);
        auto* promise = new Promise();
        if (!moduleStore_) {
            moduleStore_ = new Object();
            vm_->setGlobal(" modules", Value::object(moduleStore_));
        }
        int id = nextDynamicImport_++;
        moduleStore_->set("pending " + std::to_string(id), Value::object(promise));   // kept alive
        pendingDynamicImports_.push_back({id, url, promise});
        return Value::object(promise);
    }, 1);
    vm_->setGlobal(" import()", Value::object(dynamicImport));
}

bool ScriptContext::settleDynamicImports(TaskTurn& turn) {
    if (scriptsHeld() || !vm_) return true;
    // The ones whose source arrived (or whose module another import loaded);
    // those that these ask for wait for the next turn
    for (size_t count = pendingDynamicImports_.size(); count > 0; --count) {
        auto it = std::find_if(pendingDynamicImports_.begin(), pendingDynamicImports_.end(), [this](const PendingDynamicImport& p) {
            auto fetch = modulePrefetch_.find(p.url);
            return modules_.count(p.url) || fetch == modulePrefetch_.end() ||
                   fetch->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        });
        if (it == pendingDynamicImports_.end()) return true;
        if (turn.over()) return false;
        const PendingDynamicImport pending = *it;
        pendingDynamicImports_.erase(it);
        turn.ran = true;
        auto* promise = static_cast<Promise*>(pending.promise);
        runTask([&] {
            Value ns, thrown;
            bool ok = catchAsValue(vm_, [&] { ns = importModule(pending.url, pending.url); }, thrown);
            if (ok) settleWithModule(promise, pending.url, ns);
            else promise->reject(thrown);
        }, "dynamic import");
        if (discarded_) return true;
        moduleStore_->deleteProperty("pending " + std::to_string(pending.id));
    }
    return true;
}

}  // namespace Zepra::WebCore
