// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regex_compiler.h
 * @brief Regular expression pattern to program compiler
 */

#pragma once

#include "regex_bytecode.h"

#include <string>

namespace Zepra::Regex {

/**
 * Compiles a pattern that Frontend::regExpSyntaxError accepts for the same
 * flags. A pattern it would reject may compile to something else or fail.
 */
class RegexCompiler {
public:
    explicit RegexCompiler(const RegexFlags& flags = {});

    /** `pattern` in WTF-8, without the enclosing slashes. False with error() set when it cannot be compiled. */
    bool compile(const std::string& pattern);

    const RegexProgram& program() const { return program_; }
    RegexProgram takeProgram() { return std::move(program_); }
    const std::string& error() const { return error_; }

private:
    RegexFlags flags_;
    RegexProgram program_;
    std::string error_;
};

} // namespace Zepra::Regex
