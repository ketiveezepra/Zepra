# CMake toolchain for NeolyxOS x86-64 apps (docs/neolyxos/PORTING.md)
#
#   cmake -G Ninja -S . -B build-neolyx \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/neolyxos-x86_64.cmake \
#     -DNEOLYXOS_ROOT=/path/to/neolyx-os \
#     [-DNEOLYXOS_CXXRT=/path/to/cxx-runtime-sysroot] \
#     -DCMAKE_BUILD_TYPE=MinSizeRel
#
# NeolyxOS apps are static, freestanding x86-64 ELF files linked at
# 0x1000000 against nxlibc (sdk/libc). The host's gcc/g++ compile them.
#
# Two modes:
#   NEOLYXOS_CXXRT set    a C++ runtime built for NeolyxOS (libc++, libc++abi,
#                         libunwind on nxlibc: NeolyxOS phase 2, item N1) is
#                         used, and programs are linked.
#   NEOLYXOS_CXXRT empty  compile check: the host's C++ standard library
#                         headers stand in for the missing runtime, libraries
#                         are built, programs are compiled but not linked.
#                         This catches code that would not build for NeolyxOS
#                         (POSIX headers, __linux__ branches) today.
#
# Flags:
#   -U__linux__ ... -D__neolyx__  the host compiler defines __linux__ even
#                                 with -ffreestanding; every Linux branch
#                                 would be compiled in otherwise
#   -mno-avx -mno-avx2            the kernel saves FPU state with FXSAVE, so
#                                 AVX instructions fault (#UD)
#   -mno-red-zone -fno-pie        as nxlibc (sdk/libc/nxlibc.mk)

set(CMAKE_SYSTEM_NAME Generic)   # CMake has no NeolyxOS platform module
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(ZEPRA_TARGET_NEOLYXOS ON CACHE BOOL "Build for NeolyxOS" FORCE)

set(NEOLYXOS_ROOT "" CACHE PATH "NeolyxOS source tree (sdk/libc, sdk/nxwindow)")
set(NEOLYXOS_CXXRT "" CACHE PATH "C++ runtime sysroot for NeolyxOS (include/c++/v1, lib/libc++.a ...); empty: compile check only")

# try_compile and the compiler checks must not try to link a program
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES NEOLYXOS_ROOT NEOLYXOS_CXXRT)

if(NOT CMAKE_C_COMPILER)
    set(CMAKE_C_COMPILER gcc)
endif()
if(NOT CMAKE_CXX_COMPILER)
    set(CMAKE_CXX_COMPILER g++)
endif()

if(NOT NEOLYXOS_ROOT OR NOT EXISTS "${NEOLYXOS_ROOT}/sdk/libc/include/nx/sys.h")
    message(FATAL_ERROR "NeolyxOS toolchain: set -DNEOLYXOS_ROOT to the neolyx-os source tree "
                        "(it must contain sdk/libc/include/nx/sys.h)")
endif()

set(_nx_common "-m64 -march=x86-64 -mno-avx -mno-avx2 -mno-red-zone -fno-pie -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
-U__linux__ -U__gnu_linux__ -U__unix__ -U__unix -Ulinux -Uunix -D__neolyx__=1 -D__NEOLYXOS__=1")

execute_process(COMMAND ${CMAKE_C_COMPILER} -print-file-name=include
                OUTPUT_VARIABLE _nx_gcc_include OUTPUT_STRIP_TRAILING_WHITESPACE)

set(CMAKE_C_FLAGS_INIT "${_nx_common} -ffreestanding -fno-asynchronous-unwind-tables -nostdinc -isystem ${NEOLYXOS_ROOT}/sdk/libc/include -isystem ${_nx_gcc_include}")

if(NEOLYXOS_CXXRT)
    # Hosted C++ on nxlibc: libc++ headers first, then nxlibc, then the
    # compiler's own freestanding headers
    set(CMAKE_CXX_FLAGS_INIT "${_nx_common} -nostdinc -nostdinc++ \
-isystem ${NEOLYXOS_CXXRT}/include/c++/v1 -isystem ${NEOLYXOS_CXXRT}/include \
-isystem ${NEOLYXOS_ROOT}/sdk/libc/include -isystem ${_nx_gcc_include}")
else()
    # Compile check: host C++ headers; <nx/sys.h> after them
    set(CMAKE_CXX_FLAGS_INIT "${_nx_common} -idirafter ${NEOLYXOS_ROOT}/sdk/libc/include -DZEPRA_NEOLYX_CHECK_ONLY=1")
endif()

# Linking: crt0 first, nxlibc last, Zepra's own linker script (keeps the
# C++ exception tables that nxapp.ld throws away)
set(ZEPRA_NX_LD "${CMAKE_CURRENT_LIST_DIR}/../neolyx/zepra_nxapp.ld" CACHE FILEPATH "Linker script for NeolyxOS C++ apps")
set(_nx_crt0 "${NEOLYXOS_ROOT}/sdk/libc/build/crt0.o")
set(_nx_libc "${NEOLYXOS_ROOT}/sdk/libc/build/libnxc.a")
set(_nx_cxx_libs "")
if(NEOLYXOS_CXXRT)
    set(_nx_cxx_libs "${NEOLYXOS_CXXRT}/lib/libc++.a ${NEOLYXOS_CXXRT}/lib/libc++abi.a ${NEOLYXOS_CXXRT}/lib/libunwind.a")
endif()
set(CMAKE_EXE_LINKER_FLAGS_INIT "-nostdlib -static -no-pie -Wl,-z,noexecstack -Wl,--build-id=none -Wl,-T,${ZEPRA_NX_LD}")
set(CMAKE_CXX_LINK_EXECUTABLE
    "<CMAKE_CXX_COMPILER> <FLAGS> <CMAKE_CXX_LINK_FLAGS> <LINK_FLAGS> ${_nx_crt0} <OBJECTS> -o <TARGET> <LINK_LIBRARIES> ${_nx_cxx_libs} ${_nx_libc} -lgcc")

# Never pick up host libraries or packages
set(CMAKE_FIND_ROOT_PATH ${NEOLYXOS_ROOT} ${NEOLYXOS_CXXRT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
