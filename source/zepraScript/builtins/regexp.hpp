#pragma once
// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regexp.hpp
 * @brief JavaScript RegExp builtin (ECMA-262 22.2), backed by the Zepra::Regex engine
 */

#include "../config.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/function.hpp"
#include "regex/regex_bytecode.h"
#include "regex/regex_compiler.h"
#include "regex/regex_engine.h"
#include <memory>
#include <string>
#include <vector>

namespace Zepra::Runtime { class Context; class VM; }

namespace Zepra::Builtins {

using Runtime::Value;
using Runtime::Object;
using Runtime::ObjectType;

/**
 * @brief A RegExp instance: [[OriginalSource]], [[OriginalFlags]] and the
 * compiled matcher. `lastIndex` is an own data property, as the standard
 * has it (writable, not enumerable, not configurable).
 */
class RegExpObject : public Object {
public:
    RegExpObject(const std::string& pattern, const std::string& flags = "");

    // The source as given ("(?:)" for an empty one), in WTF-8
    const std::string& pattern() const { return pattern_; }
    const std::string& flags() const { return flagStr_; }
    bool global() const { return flags_.global; }
    bool ignoreCase() const { return flags_.ignoreCase; }
    bool multiline() const { return flags_.multiline; }
    bool dotAll() const { return flags_.dotAll; }
    bool unicode() const { return flags_.unicode; }
    bool sticky() const { return flags_.sticky; }
    bool hasIndices() const { return flags_.hasIndices; }
    bool unicodeSets() const { return flags_.unicodeSets; }
    // Flags in canonical order ("dgimsuvy"), as RegExp.prototype.flags gives them
    std::string canonicalFlags() const;
    // False for a pattern the syntax check accepts but the engine cannot compile: it never matches
    bool isValid() const { return program_ != nullptr; }
    // Makes this a RegExp of another pattern and flags (RegExp.prototype.compile); lastIndex stays
    void initialize(const std::string& pattern, const std::string& flags);

    // Groups, the whole match included
    uint32_t groupCount() const { return program_ ? program_->numGroups : 1; }
    // By group number; empty for a group without a name
    const std::vector<std::string>& groupNames() const;

    /**
     * The first match in `text` at code unit `index` or later (only there
     * when `sticky`). `slots` receives two code unit offsets per group, -1
     * for a group that took no part. Ignores lastIndex and the g and y flags.
     */
    bool match(const Runtime::String& text, size_t index, bool sticky, std::vector<int32_t>& slots) const;

private:
    std::string pattern_;
    std::string flagStr_;
    Regex::RegexFlags flags_;
    std::shared_ptr<const Regex::RegexProgram> program_;   // null when it did not compile
};

class RegExpBuiltin {
public:
    /** %RegExp.prototype%, without a prototype of its own yet. */
    static Object* createRegExpPrototype();
    /** %RegExp% for a prototype made by createRegExpPrototype, linked with it (prototype, constructor). */
    static Runtime::Function* createConstructor(Object* prototype);

    /** RegExpCreate(pattern, flags) in the running script's realm. */
    static Value create(Runtime::VM& vm, const Value& pattern, const Value& flags);
    /** IsRegExp(value) */
    static bool isRegExp(Runtime::VM& vm, const Value& value);
};

} // namespace Zepra::Builtins
