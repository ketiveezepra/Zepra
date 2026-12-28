# NeolyxOS port, phase 1 (docs/neolyxos/PORTING.md)
#
# Targets:
#   zepra_os          zepra::os, the one place that talks to the operating
#                     system (os_posix.cpp on Linux, os_neolyx.cpp on NeolyxOS)
#   nxsoft            the software renderer (SoftContext on the Canvas 2D
#                     rasteriser) and the headless platform; no OpenGL,
#                     FreeType or HarfBuzz
#   nxsoft_neolyx     the NeolyxOS window backend (libnxwindow). On Linux it
#                     is built against the fake libnxwindow for the tests.
#   zepra-soft-smoke  draws the start scene, checks it, prints RESULT: PASS
#
# Built on Linux (default build, tested in CI) and for NeolyxOS with
# cmake/toolchains/neolyxos-x86_64.cmake. Not on Windows or macOS yet:
# zepra::os has no os_win32.cpp, and os_posix.cpp's macOS branch is untested.

set(ZEPRA_SRC ${CMAKE_SOURCE_DIR}/source)
set(NXRENDER_DIR ${ZEPRA_SRC}/nxrender-cpp)
set(ZEPRA_OS_DIR ${ZEPRA_SRC}/platform/src/os)

# ---------------------------------------------------------------- zepra_os
set(ZEPRA_OS_SOURCES
    ${ZEPRA_OS_DIR}/os_common.cpp
    ${ZEPRA_OS_DIR}/dns_message.cpp
)
if(ZEPRA_TARGET_NEOLYXOS)
    list(APPEND ZEPRA_OS_SOURCES ${ZEPRA_OS_DIR}/os_neolyx.cpp)
    if(NOT NEOLYXOS_CXXRT)
        # No C++ runtime yet: the C++ ABI pieces a static program needs
        list(APPEND ZEPRA_OS_SOURCES ${ZEPRA_OS_DIR}/neolyx_cxxabi.cpp)
    endif()
else()
    list(APPEND ZEPRA_OS_SOURCES ${ZEPRA_OS_DIR}/os_posix.cpp)
endif()
add_library(zepra_os STATIC ${ZEPRA_OS_SOURCES})
target_include_directories(zepra_os PUBLIC ${ZEPRA_SRC}/platform/include)
if(ZEPRA_SINGLE_THREAD)
    target_compile_definitions(zepra_os PUBLIC ZEPRA_SINGLE_THREAD=1)
endif()

# ---------------------------------------------------------------- nxsoft
add_library(nxsoft STATIC
    ${NXRENDER_DIR}/nxgfx/soft/soft_context.cpp
    ${NXRENDER_DIR}/nxgfx/soft/bitmap_font.cpp
    ${NXRENDER_DIR}/nxgfx/canvas2d/canvas_context.cpp
    ${NXRENDER_DIR}/nxgfx/canvas2d/canvas_raster.cpp
    ${NXRENDER_DIR}/nxgfx/canvas2d/jpeg_encoder.cpp
    ${NXRENDER_DIR}/nxgfx/math/transform2d.cpp
    ${NXRENDER_DIR}/nxgfx/math/matrix.cpp
    ${NXRENDER_DIR}/platform/headless_soft.cpp
)
target_include_directories(nxsoft PUBLIC ${NXRENDER_DIR})
target_link_libraries(nxsoft PUBLIC zepra_os)

# ---------------------------------------------------------------- nxsoft_neolyx
set(NXSOFT_NEOLYX_SOURCES
    ${NXRENDER_DIR}/platform/neolyx/neolyx_platform.cpp
    ${NXRENDER_DIR}/platform/neolyx/neolyx_keymap.cpp
)
if(ZEPRA_TARGET_NEOLYXOS)
    list(APPEND NXSOFT_NEOLYX_SOURCES ${NXRENDER_DIR}/platform/neolyx/neolyx_factory.cpp)
endif()
add_library(nxsoft_neolyx STATIC ${NXSOFT_NEOLYX_SOURCES})
target_link_libraries(nxsoft_neolyx PUBLIC nxsoft)
if(ZEPRA_TARGET_NEOLYXOS)
    target_compile_definitions(nxsoft_neolyx PUBLIC ZEPRA_NEOLYX_REAL_NXWINDOW=1)
    # -idirafter, not -I: kernel/include/core has its own syscall.h and
    # memory.h, which must not hide the C and C++ library headers
    target_compile_options(nxsoft_neolyx PUBLIC
        "SHELL:-idirafter ${NEOLYXOS_ROOT}/sdk/nxwindow"
        "SHELL:-idirafter ${NEOLYXOS_ROOT}/desktop/include"
        "SHELL:-idirafter ${NEOLYXOS_ROOT}/kernel/include/core")
endif()

# ---------------------------------------------------------------- smoke program
add_library(zepra_start_scene STATIC ${CMAKE_CURRENT_SOURCE_DIR}/start_scene.cpp)
target_link_libraries(zepra_start_scene PUBLIC nxsoft)

if(ZEPRA_TARGET_NEOLYXOS AND NOT NEOLYXOS_CXXRT)
    # Compile check only: there is no C++ runtime to link against yet
    # (NeolyxOS phase 2, item N1). The libraries above are still built.
    add_library(zepra_soft_smoke_objects OBJECT ${CMAKE_CURRENT_SOURCE_DIR}/smoke_main.cpp)
    target_link_libraries(zepra_soft_smoke_objects PRIVATE nxsoft_neolyx zepra_start_scene)
    message(STATUS "NeolyxOS: NEOLYXOS_CXXRT is not set; zepra-soft-smoke is compiled, not linked")
else()
    add_executable(zepra-soft-smoke ${CMAKE_CURRENT_SOURCE_DIR}/smoke_main.cpp)
    target_link_libraries(zepra-soft-smoke PRIVATE zepra_start_scene)
    if(ZEPRA_TARGET_NEOLYXOS)
        target_link_libraries(zepra-soft-smoke PRIVATE nxsoft_neolyx ${NEOLYXOS_ROOT}/sdk/nxwindow/libnxwindow.a)
        set_target_properties(zepra-soft-smoke PROPERTIES OUTPUT_NAME zepra)
    endif()
endif()
