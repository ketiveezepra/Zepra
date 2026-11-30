// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// The few C++ ABI functions a freestanding static program needs, for
// NeolyxOS builds without a C++ runtime (NEOLYXOS_CXXRT unset). This is for
// experiments such as tools/neolyx/hello_nx.cpp: it does not provide the
// standard library, exceptions or RTTI, which need libc++/libc++abi/
// libunwind built for NeolyxOS (phase 2, item N1). Once that runtime exists
// this file is not built.
//
// - __cxa_atexit: destructors of static objects, run by
//   zepra_neolyx_run_atexit() (nxlibc's exit() does not call them yet: N2)
// - __cxa_guard_*: function-local statics; no locking (no threads)
// - __cxa_pure_virtual, operator new/delete on malloc/free

#include <cstddef>
#include <cstdlib>

extern "C" {

void* __dso_handle = &__dso_handle;

namespace {
constexpr int kMaxAtExit = 128;
struct AtExit { void (*fn)(void*); void* arg; };
AtExit g_atexit[kMaxAtExit];
int g_atexitCount = 0;
}

int __cxa_atexit(void (*fn)(void*), void* arg, void* dso) {
    (void)dso;
    if (g_atexitCount >= kMaxAtExit) return -1;
    g_atexit[g_atexitCount++] = {fn, arg};
    return 0;
}

/// Runs the registered destructors, last registered first
void zepra_neolyx_run_atexit(void) {
    while (g_atexitCount > 0) {
        AtExit e = g_atexit[--g_atexitCount];
        e.fn(e.arg);
    }
}

// The guard is 64 bits; byte 0 is set once the object is constructed
int __cxa_guard_acquire(long long* guard) { return *reinterpret_cast<char*>(guard) == 0; }
void __cxa_guard_release(long long* guard) { *reinterpret_cast<char*>(guard) = 1; }
void __cxa_guard_abort(long long* guard) { (void)guard; }

[[noreturn]] void __cxa_pure_virtual(void) { std::abort(); }

} // extern "C"

void* operator new(std::size_t size) {
    void* p = std::malloc(size ? size : 1);
    if (!p) std::abort();  // no exceptions in this mode
    return p;
}
void* operator new[](std::size_t size) { return operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
