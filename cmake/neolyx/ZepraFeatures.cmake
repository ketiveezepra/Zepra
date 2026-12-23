# Feature switches for porting (docs/neolyxos/PORTING.md, "Build options")
#
# Every switch defaults to ON, which is today's build. A NeolyxOS build
# (ZEPRA_TARGET_NEOLYXOS) turns all of them OFF, because the system has no
# threads, no executable memory, no GPU, no OpenSSL and no audio service yet.
# A switch that is OFF is passed to the code as ZEPRA_<NAME>=0.
#
# Phase 1 declares them; subsystems start honouring them one at a time. The
# table in PORTING.md lists which ones are wired up.

set(ZEPRA_FEATURE_SWITCHES
    RENDER_GL           "OpenGL renderer (GpuContext), OFF uses the software renderer"
    ENABLE_JIT          "ZepraScript JIT (needs executable memory)"
    ENABLE_WASM         "WebAssembly"
    ENABLE_CONCURRENT_GC "Concurrent and parallel garbage collector threads"
    ENABLE_WORKERS      "Web Workers"
    ENABLE_MEDIA        "Audio and video playback (nxmedia, nxaudio)"
    ENABLE_FFMPEG       "FFmpeg codecs loaded at run time"
    ENABLE_WEBGL        "WebGL"
    ENABLE_WEBGPU       "WebGPU"
    ENABLE_DEVTOOLS     "Developer tools"
    ENABLE_AI_SIDEBAR   "AI sidebar"
    ENABLE_PDF          "PDF viewer"
    ENABLE_AUTH         "Zepra account sign-in (json-c, OpenSSL)"
    ENABLE_UPDATE_CHECKER "Update checks"
    ENABLE_HARFBUZZ     "HarfBuzz text shaping"
)

list(LENGTH ZEPRA_FEATURE_SWITCHES _zf_len)
math(EXPR _zf_last "${_zf_len} - 1")
foreach(_zf_i RANGE 0 ${_zf_last} 2)
    math(EXPR _zf_doc "${_zf_i} + 1")
    list(GET ZEPRA_FEATURE_SWITCHES ${_zf_i} _zf_name)
    list(GET ZEPRA_FEATURE_SWITCHES ${_zf_doc} _zf_text)
    if(ZEPRA_TARGET_NEOLYXOS)
        set(ZEPRA_${_zf_name} OFF CACHE BOOL "${_zf_text}" FORCE)
    else()
        option(ZEPRA_${_zf_name} "${_zf_text}" ON)
    endif()
    # Only a switched-off feature is passed down (=0): an ON switch leaves the
    # code's own default alone, so the default build is unchanged (for
    # example config.hpp keeps ZEPRA_ENABLE_JIT at 0 until the JIT exists)
    if(NOT ZEPRA_${_zf_name})
        add_compile_definitions(ZEPRA_${_zf_name}=0)
    endif()
endforeach()

# Which TLS library NXNet uses: openssl (today), nxtls (NeolyxOS's TLS 1.3
# library, once packaged for apps) or none (http:// only)
if(ZEPRA_TARGET_NEOLYXOS)
    set(ZEPRA_TLS_BACKEND "none" CACHE STRING "TLS library: openssl, nxtls or none")
    set(ZEPRA_FONT_BACKEND "bitmap" CACHE STRING "Font rasteriser: freetype or bitmap")
    set(ZEPRA_PLATFORM_BACKEND "neolyx" CACHE STRING "Window backend: x11, headless or neolyx")
else()
    set(ZEPRA_TLS_BACKEND "openssl" CACHE STRING "TLS library: openssl, nxtls or none")
    set(ZEPRA_FONT_BACKEND "freetype" CACHE STRING "Font rasteriser: freetype or bitmap")
    set(ZEPRA_PLATFORM_BACKEND "x11" CACHE STRING "Window backend: x11, headless or neolyx")
endif()
set_property(CACHE ZEPRA_TLS_BACKEND PROPERTY STRINGS openssl nxtls none)
set_property(CACHE ZEPRA_FONT_BACKEND PROPERTY STRINGS freetype bitmap)
set_property(CACHE ZEPRA_PLATFORM_BACKEND PROPERTY STRINGS x11 headless neolyx)

if(ZEPRA_SINGLE_THREAD)
    add_compile_definitions(ZEPRA_SINGLE_THREAD=1)
endif()

message(STATUS "Zepra target: ${ZEPRA_PLATFORM_BACKEND} backend, TLS ${ZEPRA_TLS_BACKEND}, "
               "fonts ${ZEPRA_FONT_BACKEND}, single-thread ${ZEPRA_SINGLE_THREAD}")
