// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// The smallest C++ program for NeolyxOS: proves the toolchain flags and
// cmake/neolyx/zepra_nxapp.ld (static constructors run, function-local
// statics work, the ELF passes tools/neolyx/check_elf.sh).
//
// With the NeolyxOS SDK (nxlibc's crt0 calls main):
//   g++ $(NX flags) -c hello_nx.cpp && g++ -nostdlib -static -no-pie \
//     -T cmake/neolyx/zepra_nxapp.ld crt0.o hello_nx.o neolyx_cxxabi.o libnxc.a
// On any Linux host (HELLO_NX_HOST_LINK_TEST, no SDK): defines its own
// _start so the link and the ELF layout can be checked; it is never run.

#if defined(HELLO_NX_HOST_LINK_TEST)

namespace {
struct Greeter {
    int value;
    Greeter() : value(42) {}
};
Greeter g_greeter;  // runs from .init_array

int counter() {
    static int calls = 0;  // a function-local static
    return ++calls;
}
}

extern "C" [[noreturn]] void _start() {
    volatile int v = g_greeter.value + counter();
    (void)v;
    for (;;) {}
}

#else

#include "zepra/os/log.h"

namespace {
struct Greeter {
    const char* text;
    Greeter() : text("hello from C++ on NeolyxOS") {}
};
Greeter g_greeter;
}

int main() {
    zepra::os::logLine(g_greeter.text);
    zepra::os::printLine("RESULT: PASS");
    return 0;
}

#endif
