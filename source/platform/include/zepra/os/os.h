// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Which operating system Zepra is built for, as 0/1 macros:
//   ZEPRA_OS_WINDOWS, ZEPRA_OS_MACOS, ZEPRA_OS_LINUX, ZEPRA_OS_NEOLYX
// and ZEPRA_OS_POSIX (Linux and macOS: unistd.h, pthreads, mmap exist).
//
// NeolyxOS is checked first. Its toolchain (cmake/toolchains/neolyxos-x86_64.cmake)
// builds with the host's x86_64-linux-gnu compiler, which still defines
// __linux__ even with -ffreestanding; the toolchain undefines it and defines
// __neolyx__, and this header also refuses to treat a __neolyx__ build as Linux.
//
// An operating system this header does not know is an error, not "assume
// Linux": a silent Linux guess compiled POSIX calls into ports that have none.
//
// ZEPRA_FAKE_OS_NEOLYX (tests only) forces the NeolyxOS answer on a Linux
// host, so the detection can be checked without the cross toolchain.

#pragma once

#if defined(ZEPRA_FAKE_OS_NEOLYX) && !defined(__neolyx__)
#  define __neolyx__ 1
#endif

#if defined(__neolyx__)
#  define ZEPRA_OS_WINDOWS 0
#  define ZEPRA_OS_MACOS   0
#  define ZEPRA_OS_LINUX   0
#  define ZEPRA_OS_NEOLYX  1
#  define ZEPRA_OS_POSIX   0
#  define ZEPRA_OS_NAME    "NeolyxOS"
#elif defined(_WIN32) || defined(_WIN64)
#  define ZEPRA_OS_WINDOWS 1
#  define ZEPRA_OS_MACOS   0
#  define ZEPRA_OS_LINUX   0
#  define ZEPRA_OS_NEOLYX  0
#  define ZEPRA_OS_POSIX   0
#  define ZEPRA_OS_NAME    "Windows"
#elif defined(__APPLE__) && defined(__MACH__)
#  define ZEPRA_OS_WINDOWS 0
#  define ZEPRA_OS_MACOS   1
#  define ZEPRA_OS_LINUX   0
#  define ZEPRA_OS_NEOLYX  0
#  define ZEPRA_OS_POSIX   1
#  define ZEPRA_OS_NAME    "macOS"
#elif defined(__linux__)
#  define ZEPRA_OS_WINDOWS 0
#  define ZEPRA_OS_MACOS   0
#  define ZEPRA_OS_LINUX   1
#  define ZEPRA_OS_NEOLYX  0
#  define ZEPRA_OS_POSIX   1
#  define ZEPRA_OS_NAME    "Linux"
#else
#  error "zepra/os/os.h: unknown operating system (add it here; Zepra no longer assumes Linux)"
#endif

// Threads: a NeolyxOS build has no user threads yet (no TLS, no thread
// syscalls), so it is always single-threaded. Other builds can opt in with
// -DZEPRA_SINGLE_THREAD=1 to test the same code paths on Linux.
#if ZEPRA_OS_NEOLYX && !defined(ZEPRA_SINGLE_THREAD)
#  define ZEPRA_SINGLE_THREAD 1
#endif

#if defined(ZEPRA_SINGLE_THREAD) && ZEPRA_SINGLE_THREAD
#  define ZEPRA_THREAD_LOCAL
#else
#  define ZEPRA_THREAD_LOCAL thread_local
#endif
