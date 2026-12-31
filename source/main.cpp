// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file main.cpp
 * @brief ZepraBrowser Entry Point - Native Rendering Only
 * 
 * ============================================================================
 *                          ⚠️  IMPORTANT NOTICE  ⚠️
 * ============================================================================
 * 
 * DO NOT USE SDL IN THIS PROJECT!
 * 
 * ZepraBrowser uses ONLY native rendering systems:
 * 
 *   ┌─────────────────────────────────────────────────────────────────────┐
 *   │  RENDERING STACK (Native - No Third-Party UI Libraries)            │
 *   ├─────────────────────────────────────────────────────────────────────┤
 *   │                                                                     │
 *   │   ┌─────────────────┐    ┌──────────────────┐                      │
 *   │   │    NXGFX        │    │    NXRender      │                      │
 *   │   │  (Rust/C++)     │    │  (Rust Widgets)  │                      │
 *   │   │  Direct OpenGL  │    │  Compositor      │                      │
 *   │   └────────┬────────┘    └────────┬─────────┘                      │
 *   │            │                      │                                 │
 *   │            ▼                      ▼                                 │
 *   │   ┌────────────────────────────────────────┐                       │
 *   │   │              OpenGL / Vulkan           │                       │
 *   │   └────────────────────────────────────────┘                       │
 *   │                        │                                            │
 *   │                        ▼                                            │
 *   │   ┌────────────────────────────────────────┐                       │
 *   │   │           X11 / Wayland / OS           │                       │
 *   │   └────────────────────────────────────────┘                       │
 *   │                                                                     │
 *   └─────────────────────────────────────────────────────────────────────┘
 * 
 * NXRender Location: source/nxrender-cpp/
 *   - nxgfx/          GPU graphics backend (Rust)
 *   - nxrender-core/  Compositor & surfaces
 *   - nxrender-widgets/ UI widgets (Button, TextField, etc.)
 *   - nxrender-layout/  Flexbox/Grid layout engine
 *   - nxrender-theme/   Theming system
 *   - nxrender-input/   Mouse/keyboard/touch handling
 *   - nxrender-animation/ Animation system
 * 
 * C++ Native Components:
 *   - include/nxsvg.h   Custom SVG parser (pure C++)
 *   - include/nxfont.h  FreeType font renderer (pure C++)
 * 
 * WHY NO SDL:
 *   1. SDL is designed for games, not browsers
 *   2. Not optimized for complex UI rendering
 *   3. External dependency we cannot fully trust/control
 *   4. Real browsers (Firefox, Chrome, Safari) build their own stack
 *   5. Performance: direct OpenGL is faster for our use case
 * 
 * ============================================================================
 */

#include "version.h"
#include <cstdlib>
#include <iostream>
#include <string>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#if defined(__APPLE__)
#include <openssl/x509.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#include <winsock2.h>
#pragma comment(lib, "ws2_32.lib")
#endif

// Forward declaration - implementation in zepra_browser.cpp
extern int zepra_main(int argc, char* argv[]);
#ifdef ZEPRA_PAGE_PROCESS
[[noreturn]] extern void zepra_page_main();   // UI/browser/page_process.hpp
#endif

// glibc's malloc keeps freed memory as holes the browser never gets back: up to
// 8 heaps per core, one per thread that allocates, and large blocks carved from
// them. With 10 sites in tabs (background ones unloaded) this holds 588 MB, and
// 346 MB once they are closed; with these settings 484-508 and 262-269 MB, at
// the same load and script speed. Set before any thread starts. The engine
// library leaves the allocator to the program that embeds it.
// ZEPRA_MALLOC_DEFAULTS=1 keeps glibc's own settings (to compare).
static void tuneAllocator() {
#if defined(__GLIBC__)
    const char* keep = std::getenv("ZEPRA_MALLOC_DEFAULTS");
    if (keep && *keep && *keep != '0') return;
    mallopt(M_ARENA_MAX, 2);                   // two heaps, not one per thread
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);      // 64 KB and up: own mapping, returned when freed
    mallopt(M_TRIM_THRESHOLD, 1024 * 1024);    // free space at the top goes back past 1 MB
#endif
}

// OpenSSL looks for trusted certificates in the folder it was built with, which
// is Homebrew's and missing on most Macs. macOS keeps its own list of trusted
// authorities as a file too; OpenSSL reads the one this variable names.
static void useSystemCertificates() {
#if defined(__APPLE__)
    // (with Homebrew there, its list stays: it also has the authorities added to this Mac)
    if (std::getenv(X509_get_default_cert_file_env()) || access(X509_get_default_cert_file(), R_OK) == 0) return;
    const char* const file = "/etc/ssl/cert.pem";
    if (access(file, R_OK) == 0) setenv(X509_get_default_cert_file_env(), file, 1);
#endif
}

int main(int argc, char* argv[]) {
    tuneAllocator();
    useSystemCertificates();
#ifdef ZEPRA_PAGE_PROCESS
    // One page, for the browser that started this process
    if (argc > 1 && std::string(argv[1]) == "--page-process") zepra_page_main();
#endif
    std::cout << "╔══════════════════════════════════════════════════════════╗" << std::endl;
    {
        // Centred in the 58 columns of the box
        const std::string title = "ZepraBrowser v" ZEPRA_VERSION_STRING;
        const size_t space = title.size() < 58 ? 58 - title.size() : 0;
        std::cout << "║" << std::string(space / 2, ' ') << title << std::string(space - space / 2, ' ') << "║" << std::endl;
    }
    std::cout << "║                                                          ║" << std::endl;
    std::cout << "║  Rendering: NXRender + NXGFX (Native, No SDL)            ║" << std::endl;
    std::cout << "║  Graphics:  OpenGL Direct                                ║" << std::endl;
    std::cout << "║  Fonts:     FreeType (nxfont.h)                          ║" << std::endl;
    std::cout << "║  Icons:     nanosvg (webCore/browser/svg_raster)         ║" << std::endl;
    std::cout << "╚══════════════════════════════════════════════════════════╝" << std::endl;
    std::cout << std::endl;
    
    // Parse arguments
    if (argc > 1) {
        std::string arg = argv[1];
        
        if (arg == "--version" || arg == "-v") {
            std::cout << "ZepraBrowser " ZEPRA_VERSION_STRING << std::endl;
            std::cout << "Built with:" << std::endl;
            std::cout << "  - NXRender (source/nxrender-cpp/)" << std::endl;
            std::cout << "  - NXGFX OpenGL Backend" << std::endl;
            std::cout << "  - NxSVG Icon Loader" << std::endl;
            std::cout << "  - NxFont FreeType Renderer" << std::endl;
            std::cout << "  - NO SDL (Native Rendering Only)" << std::endl;
            return 0;
        }
        
        if (arg == "--help" || arg == "-h") {
            std::cout << "ZepraBrowser - Web Browser for NeolyxOS" << std::endl;
            std::cout << std::endl;
            std::cout << "Usage: zepra_browser [OPTIONS] [URL]" << std::endl;
            std::cout << std::endl;
            std::cout << "Options:" << std::endl;
            std::cout << "  -h, --help       Show this help message" << std::endl;
            std::cout << "  -v, --version    Show version information" << std::endl;
            std::cout << std::endl;
            std::cout << "Rendering Stack:" << std::endl;
            std::cout << "  NXRender:  source/nxrender-cpp/" << std::endl;
            std::cout << "  NXGFX:     source/nxrender-cpp/nxgfx/" << std::endl;
            std::cout << "  NxSVG:     include/nxsvg.h" << std::endl;
            std::cout << "  NxFont:    include/nxfont.h" << std::endl;
            std::cout << std::endl;
            std::cout << "NOTE: This browser uses ONLY native rendering." << std::endl;
            std::cout << "      SDL is NOT used. See main.cpp for details." << std::endl;
            return 0;
        }
    }
    
    // Launch browser with native NXRender stack
    std::cout << "[Init] Starting NXRender engine..." << std::endl;
    std::cout << "[Init] NXRender path: source/nxrender-cpp/" << std::endl;
    std::cout << "[Init] NXGFX path: source/nxrender-cpp/nxgfx/" << std::endl;
    std::cout << std::endl;
    
    // Note: The actual browser implementation is in zepra_browser.cpp
    // which uses native platform + OpenGL + nxsvg.h + nxfont.h
    // No SDL dependency anywhere in the rendering pipeline
    
    // Initialize Winsock on Windows (required before any socket call)
#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "[Fatal] WSAStartup failed" << std::endl;
        return 1;
    }
    std::cout << "[Init] Winsock initialized" << std::endl;
#endif
    
    // Actually launch the browser GUI
    int result = zepra_main(argc, argv);
    
#ifdef _WIN32
    WSACleanup();
#endif
    
    return result;
}


/*
 * ============================================================================
 *                        BUILD INSTRUCTIONS
 * ============================================================================
 * 
 * To compile ZepraBrowser with native rendering:
 * 
 *   cd apps/zeprabrowser
 *   g++ src/zepra_browser.cpp -o zepra_browser \
 *       -I./src -I./include \
 *       -lX11 -lGL -lGLU -lfreetype \
 *       -I/usr/include/freetype2 \
 *       -std=c++17
 * 
 * Dependencies (system packages, NOT SDL):
 *   - libx11-dev      (X11 window system)
 *   - libgl1-mesa-dev (OpenGL)
 *   - libglu1-mesa-dev (GLU utilities)
 *   - libfreetype-dev  (Font rendering)
 * 
 * ============================================================================
 *                        ❌ DO NOT ADD SDL ❌
 * ============================================================================
 * 
 * If you are tempted to add SDL, STOP and consider:
 *   1. Use nxsvg.h for SVG icons
 *   2. Use nxfont.h for text rendering
 *   3. Use NXRender Rust FFI for widgets
 *   4. Use X11/OpenGL directly for window/graphics
 * 
 * The goal is a fully native rendering stack like Firefox/Chrome/Safari.
 * 
 * ============================================================================
 */
