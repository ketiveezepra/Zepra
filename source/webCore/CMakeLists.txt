# WebCore CMakeLists.txt
# NOTE: Source files are missing - using pre-built library if available
cmake_minimum_required(VERSION 3.16)
project(WebCore VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Check if pre-built library exists
set(PREBUILT_LIB "${CMAKE_CURRENT_SOURCE_DIR}/build/libwebcore.a")

if(EXISTS ${PREBUILT_LIB})
    # Use pre-built library (source files are missing)
    message(STATUS "WebCore: Using pre-built library ${PREBUILT_LIB}")
    
    # Create interface library for includes (IMPORTED targets don't propagate includes well)
    add_library(webcore INTERFACE)
    
    # Link the pre-built static library
    target_link_libraries(webcore INTERFACE ${PREBUILT_LIB})
    
    # Set include directories - these will be propagated to consumers
    target_include_directories(webcore INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../zepraScript
        ${CMAKE_CURRENT_SOURCE_DIR}/../NXNet/networking/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../NXNet/networking
        ${CMAKE_SOURCE_DIR}/source/nxrender-cpp/include
        ${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/source/integration/include
    )
    
    # Find and link dependencies that the pre-built library needs
    find_package(OpenGL QUIET)
    if(OpenGL_FOUND)
        target_link_libraries(webcore INTERFACE OpenGL::GL)
        target_compile_definitions(webcore INTERFACE ZEPRA_HAS_OPENGL)
    endif()
    
    # Link with zepra-core and networking if available (these were linked when building libwebcore.a)
    if(TARGET zepra-core)
        target_link_libraries(webcore INTERFACE zepra-core)
    endif()
    if(TARGET networking)
        target_link_libraries(webcore INTERFACE networking)
    endif()
    
else()
    # Source-based build (requires source files in )
    message(STATUS "WebCore: Building from source")
    
    # Include directories
    include_directories(${CMAKE_CURRENT_SOURCE_DIR})
    
    # ZepraScript include path
    set(ZEPRASCRIPT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../zepraScript)
    include_directories(${ZEPRASCRIPT_DIR})
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../NXNet/networking/include)
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../NXNet/networking)
    
    # Include main include directory for nxsvg.h, nxrender.h, nxfont.h
    include_directories(${CMAKE_SOURCE_DIR}/include)
    include_directories(${CMAKE_SOURCE_DIR}/source/integration)
    include_directories(${CMAKE_SOURCE_DIR}/source/integration/include)
    include_directories(${CMAKE_SOURCE_DIR}/source/nxrender-cpp)
    include_directories(${CMAKE_SOURCE_DIR}/UI)
    include_directories(${CMAKE_SOURCE_DIR}/source/zepraEngine)
    
    # Source files - check which ones exist
    set(WEBCORE_SOURCES "")
    
    # Core sources
    # Find all source files in feature directories
    # (checked again on every build: a new file is compiled without a manual
    # configure)
    file(GLOB_RECURSE WEBCORE_SOURCES CONFIGURE_DEPENDS
        "css/*.cpp"
        "html/*.cpp"
        "browser/*.cpp"
        "scripting/*.cpp"
        "rendering/*.cpp"
        "graphics/*.cpp"
        "dom/*.cpp"
        "core/*.cpp"
    )
    if(APPLE OR WIN32)
        # X11-only key table, not used by the browser (input goes through NXRender)
        list(FILTER WEBCORE_SOURCES EXCLUDE REGEX "browser/keyboard_handler[.]cpp$")
    endif()
    
    if(WEBCORE_SOURCES)
        # Find OpenGL for GPU rendering
        find_package(OpenGL QUIET)
        
        # Library target
        add_library(webcore STATIC ${WEBCORE_SOURCES})
        
        target_include_directories(webcore PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/../zepraScript
            ${CMAKE_CURRENT_SOURCE_DIR}/../NXNet/networking/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../NXNet/networking
            ${CMAKE_SOURCE_DIR}/source/nxrender-cpp/include
            ${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/source/integration/include
        )
        
        # Link with ZepraScript (if available)
        if(TARGET zepra-core)
            target_link_libraries(webcore PUBLIC zepra-core)
            target_compile_definitions(webcore PUBLIC USE_ZEPRASCRIPT)
        endif()
        
        # Link with Networking (document.cookie reads its jar). By name: NXNet
        # is added after this directory, so if(TARGET) would never see it
        target_link_libraries(webcore PUBLIC networking)
        if(WIN32)
            # Winsock, after networking on the link line: WebSocket and EventSource
            # use its DNS resolver, which calls inet_ntop and gai_strerror
            target_link_libraries(webcore PUBLIC ws2_32)
        endif()

        # NXRender: the Canvas 2D context behind <canvas> (scripting/canvas_bindings.cpp)
        target_link_libraries(webcore PUBLIC nxrender)
        # NXMedia: playback behind <video>/<audio> (scripting/media_bindings.cpp)
        target_link_libraries(webcore PUBLIC nxmedia)
        # OpenSSL's libcrypto: crypto.subtle (scripting/webcrypto_algorithms.cpp)
        if(NOT TARGET OpenSSL::Crypto)
            find_package(OpenSSL QUIET)
        endif()
        if(TARGET OpenSSL::Crypto)
            target_link_libraries(webcore PUBLIC OpenSSL::Crypto)
        elseif(OPENSSL_LIBRARIES)
            if(OPENSSL_INCLUDE_DIRS)
                target_include_directories(webcore PUBLIC ${OPENSSL_INCLUDE_DIRS})
            endif()
            target_link_libraries(webcore PUBLIC ${OPENSSL_LIBRARIES})
        endif()
        # zlib: CompressionStream and DecompressionStream (scripting/platform_apis_compression.cpp),
        # which leaves them out where zlib.h is missing
        find_package(ZLIB QUIET)
        if(ZLIB_FOUND)
            target_link_libraries(webcore PUBLIC ZLIB::ZLIB)
        else()
            # Only when the library is there: without zlib's development files
            # the code is compiled out and -lz would not link
            find_library(ZEPRA_WEBCORE_ZLIB z)
            if(ZEPRA_WEBCORE_ZLIB)
                target_link_libraries(webcore PUBLIC ${ZEPRA_WEBCORE_ZLIB})
            endif()
        endif()
        
        if(OpenGL_FOUND)
            target_link_libraries(webcore PUBLIC OpenGL::GL)
            target_compile_definitions(webcore PUBLIC ZEPRA_HAS_OPENGL)
        endif()

        # FreeType for font rendering
        find_package(Freetype QUIET)
        if(Freetype_FOUND OR FREETYPE_FOUND)
            target_link_libraries(webcore PUBLIC Freetype::Freetype)
            target_compile_definitions(webcore PUBLIC ZEPRA_HAS_FREETYPE)
            message(STATUS "WebCore: FreeType found — font rendering enabled")
        else()
            # Windows: try vcpkg / manual path
            find_path(FREETYPE_INCLUDE_DIR ft2build.h
                PATHS
                    "C:/msys64/mingw64/include/freetype2"
                    "C:/vcpkg/installed/x64-windows/include"
                    "$ENV{FREETYPE_DIR}/include"
            )
            find_library(FREETYPE_LIBRARY NAMES freetype
                PATHS
                    "C:/msys64/mingw64/lib"
                    "C:/vcpkg/installed/x64-windows/lib"
                    "$ENV{FREETYPE_DIR}/lib"
            )
            if(FREETYPE_INCLUDE_DIR AND FREETYPE_LIBRARY)
                target_include_directories(webcore PUBLIC ${FREETYPE_INCLUDE_DIR})
                target_link_libraries(webcore PUBLIC ${FREETYPE_LIBRARY})
                target_compile_definitions(webcore PUBLIC ZEPRA_HAS_FREETYPE)
                message(STATUS "WebCore: FreeType found (manual) — font rendering enabled")
            else()
                message(WARNING "WebCore: FreeType not found — install with: pacman -S mingw-w64-x86_64-freetype or vcpkg install freetype")
            endif()
        endif()
        
        # fontconfig (Linux): which installed font a family name stands for
        if(UNIX AND NOT APPLE)
            find_package(PkgConfig QUIET)
            if(PkgConfig_FOUND)
                pkg_check_modules(WEBCORE_FONTCONFIG QUIET fontconfig)
            endif()
            if(WEBCORE_FONTCONFIG_FOUND)
                target_include_directories(webcore PRIVATE ${WEBCORE_FONTCONFIG_INCLUDE_DIRS})
                target_link_libraries(webcore PUBLIC ${WEBCORE_FONTCONFIG_LINK_LIBRARIES})
                target_compile_definitions(webcore PRIVATE ZEPRA_HAS_FONTCONFIG)
            else()
                message(WARNING "WebCore: fontconfig not found; font families map to a fixed list (install libfontconfig-dev)")
            endif()
        endif()

        # Export settings
        set_target_properties(webcore PROPERTIES
            POSITION_INDEPENDENT_CODE ON
        )
    else()
        message(FATAL_ERROR "WebCore: No source files found and no pre-built library available. "
                           "Please either restore source files in  or the pre-built library.")
    endif()
endif()
