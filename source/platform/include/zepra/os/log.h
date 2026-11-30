// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Lowest-level log line: stderr on desktop systems, the kernel debug log
// (serial console) on NeolyxOS, cut into pieces of at most 255 bytes.

#pragma once

#include <string_view>

namespace zepra::os {

void logLine(std::string_view line);
/// Writes to standard output where there is one (smoke-test RESULT lines);
/// NeolyxOS sends it to the debug log, which is what qemu_run.sh reads
void printLine(std::string_view line);

/// Installs the crash-signal handler where the system has signals; no-op on
/// NeolyxOS (the kernel logs the fault and ends the process)
void installCrashHandler(void (*onCrash)(int signal));

} // namespace zepra::os
