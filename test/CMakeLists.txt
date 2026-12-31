
# Test Directory CMake Configuration
message(STATUS "Configuring tests...")

# =============================================================================
# Legacy test targets (disabled — source paths need migration from src/ to source/)
# =============================================================================
if(FALSE)

# Test 1: Zepra Basic Test
add_executable(zepra_test test_basic.cpp 
    ${PROJECT_SOURCE_DIR}/src/search/ketivee_search.cpp
    ${PROJECT_SOURCE_DIR}/src/engine/html_parser_stub.cpp
)
if(SDL2_FOUND)
    if(SDL2_LIBRARIES)
        target_link_libraries(zepra_test ${SDL2_LIBRARIES})
        target_include_directories(zepra_test PRIVATE ${SDL2_INCLUDE_DIRS})
    else()
        target_link_libraries(zepra_test SDL2::SDL2)
    endif()
endif()
if(CURL_FOUND)
    if(CURL_LIBRARIES)
        target_link_libraries(zepra_test ${CURL_LIBRARIES})
        target_include_directories(zepra_test PRIVATE ${CURL_INCLUDE_DIRS})
    else()
        target_link_libraries(zepra_test CURL::libcurl)
    endif()
endif()
target_link_libraries(zepra_test ${OPENGL_LIBRARIES} ${PLATFORM_LIBS} zepra-core webcore zepra-integration)

# Test 2: Configuration Test
add_executable(config_test config_test.cpp ${PROJECT_SOURCE_DIR}/src/config/config_manager.cpp)
target_include_directories(config_test PRIVATE ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)

enable_testing()
add_test(NAME ZepraBasicTest COMMAND zepra_test)

# Test 4: Browser Test Runner
add_executable(browser_test_runner browser_test_runner.cpp)
target_include_directories(browser_test_runner PRIVATE
    ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/source/webCore/include ${PROJECT_SOURCE_DIR}/source/zepraScript/include
)
target_link_libraries(browser_test_runner zepra-core webcore zepra-integration ${OPENGL_LIBRARIES} ${PLATFORM_LIBS})
add_test(NAME BrowserTestRunner COMMAND browser_test_runner)

# Test 5: CSS Cascade Test Suite
add_executable(css_cascade_test css_cascade_test.cpp)
target_include_directories(css_cascade_test PRIVATE
    ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/source/webCore/include
)
target_link_libraries(css_cascade_test webcore ${PLATFORM_LIBS})
add_test(NAME CSSCascadeTest COMMAND css_cascade_test)

# Test 3: Visual Test for NxSVG
if(USE_NXRENDER)
    add_executable(visual_test_nxsvg visual_test_nxsvg.cpp)
    target_link_libraries(visual_test_nxsvg nxrender ${X11_LIBRARIES} GL GLX pthread dl m Freetype::Freetype)
    target_include_directories(visual_test_nxsvg PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/source/nxrender-cpp/include
        ${X11_INCLUDE_DIR} ${FREETYPE_INCLUDE_DIRS}
    )
endif()

endif() # END Legacy test targets

# =============================================================================
# GTest-based targets
# =============================================================================
enable_testing()

find_package(GTest QUIET)
if(NOT GTest_FOUND)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.14.0
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
endif()

# Test 6: nxhttp Security Tests
add_executable(nxhttp_security_test nxhttp_security_test.cpp)
target_include_directories(nxhttp_security_test PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/source/NXNet/nxhttp
    ${PROJECT_SOURCE_DIR}/source/NXNet/networking
)
target_link_libraries(nxhttp_security_test nxhttp networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(nxhttp_security_test pthread)
endif()
add_test(NAME NxHttpSecurityTest COMMAND nxhttp_security_test)

# Test 7: nxhttp URL Tests
add_executable(nxhttp_tests nxhttp_tests.cpp)
target_include_directories(nxhttp_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/source/NXNet/nxhttp
    ${PROJECT_SOURCE_DIR}/source/NXNet/networking
)
target_link_libraries(nxhttp_tests nxhttp networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(nxhttp_tests pthread)
endif()
add_test(NAME NxHttpTests COMMAND nxhttp_tests)

# Cookie rules (RFC 6265bis) and the sites they compare
add_executable(cookie_policy_tests cookie_policy_tests.cpp)
target_link_libraries(cookie_policy_tests networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(cookie_policy_tests pthread)
endif()
add_test(NAME CookiePolicyTests COMMAND cookie_policy_tests)

# Test 8: nxcrypto Tests
add_executable(nxcrypto_tests nxcrypto_tests.cpp)
target_include_directories(nxcrypto_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/source/NXNet/nxcrypto
)
target_link_libraries(nxcrypto_tests nxcrypto GTest::gtest GTest::gtest_main)
if(WIN32)
    target_link_libraries(nxcrypto_tests ${OPENSSL_LIBRARIES})
elseif(APPLE)
    # Homebrew OpenSSL is not on the default linker path; use the found paths
    target_link_libraries(nxcrypto_tests ${OPENSSL_LIBRARIES})
else()
    target_link_libraries(nxcrypto_tests pthread ssl crypto)
endif()
add_test(NAME NxCryptoTests COMMAND nxcrypto_tests)

# The encrypted password vault
add_executable(vault_tests vault_tests.cpp local_accounts_tests.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/local_accounts.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/user_data.cpp)
target_include_directories(vault_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_compile_definitions(vault_tests PRIVATE VAULT_TEST_RESOURCES="${CMAKE_CURRENT_SOURCE_DIR}/vault")
target_link_libraries(vault_tests zepra_vault GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(vault_tests pthread)
endif()
add_test(NAME VaultTests COMMAND vault_tests)

# =============================================================================
# NXRender-cpp Tests
# =============================================================================
add_executable(nxrender_tests nxrender_tests.cpp canvas2d_tests.cpp)
target_include_directories(nxrender_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/source/nxrender-cpp
)
target_link_libraries(nxrender_tests
    nxrender
    GTest::gtest
    GTest::gtest_main
    Freetype::Freetype
    z
)
if(WIN32)
    target_link_libraries(nxrender_tests opengl32 gdi32)
elseif(APPLE)
    # Cocoa/OpenGL frameworks come with nxrender
    target_link_libraries(nxrender_tests pthread)
else()
    target_link_libraries(nxrender_tests GL X11 pthread)
endif()
add_test(NAME NxRenderTests COMMAND nxrender_tests)

# Drawing without a window (Linux): the offscreen context, the lookup of GL
# functions with it, and the ZEPRA_OFFSCREEN test hook. ENABLE_EXPORTS: the
# program counts the graphics cards that Mesa's libraries open.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(offscreen_fake_egl MODULE offscreen_fake_egl.cpp)
    add_executable(offscreen_gl_tests offscreen_gl_tests.cpp)
    set_target_properties(offscreen_gl_tests PROPERTIES ENABLE_EXPORTS ON)
    add_dependencies(offscreen_gl_tests offscreen_fake_egl)
    target_compile_definitions(offscreen_gl_tests PRIVATE OFFSCREEN_FAKE_EGL="$<TARGET_FILE:offscreen_fake_egl>")
    target_include_directories(offscreen_gl_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(offscreen_gl_tests nxrender GTest::gtest Freetype::Freetype z GL X11 pthread ${CMAKE_DL_LIBS})
    add_test(NAME OffscreenGlTests COMMAND offscreen_gl_tests)
    set_tests_properties(OffscreenGlTests PROPERTIES TIMEOUT 300)

    # The main loop with a platform of the test's own
    add_executable(nxrender_loop_tests nxrender_loop_tests.cpp)
    target_include_directories(nxrender_loop_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(nxrender_loop_tests nxrender GTest::gtest GTest::gtest_main Freetype::Freetype z GL X11 pthread
                          ${CMAKE_DL_LIBS})
    add_test(NAME NxRenderLoopTests COMMAND nxrender_loop_tests)
    set_tests_properties(NxRenderLoopTests PROPERTIES TIMEOUT 60)
endif()

# The text field of the sign-in dialogs: editing keys, selection, copy and paste
add_executable(auth_ui_tests auth_ui_tests.cpp
               ${PROJECT_SOURCE_DIR}/UI/settings/auth_ui.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/devtools/text_field.cpp)
target_include_directories(auth_ui_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/UI
    ${PROJECT_SOURCE_DIR}/source/platform/include
    ${PROJECT_SOURCE_DIR}/source/integration
    ${PROJECT_SOURCE_DIR}/source/webCore
    ${PROJECT_SOURCE_DIR}/source/nxrender-cpp
)
target_link_libraries(auth_ui_tests nxrender GTest::gtest GTest::gtest_main Freetype::Freetype z)
if(WIN32)
    target_link_libraries(auth_ui_tests opengl32 gdi32)
elseif(APPLE)
    target_link_libraries(auth_ui_tests pthread)
else()
    target_link_libraries(auth_ui_tests GL X11 pthread)
endif()
add_test(NAME AuthUiTests COMMAND auth_ui_tests)

# =============================================================================
# NxPdf Test Runner
# =============================================================================
add_executable(nxpdf_test nxpdf_test.cpp)
target_include_directories(nxpdf_test PRIVATE ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
target_link_libraries(nxpdf_test nxrender z Freetype::Freetype)
if(NOT WIN32)
    target_link_libraries(nxpdf_test pthread)
endif()
add_test(NAME NxPdfTest COMMAND nxpdf_test
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/hello.pdf "Hello NXRender")

# =============================================================================
# ZepraEngine Tests
# =============================================================================
add_executable(zepra_engine_tests
    zepra_engine_tests.cpp
    ${PROJECT_SOURCE_DIR}/source/zepraEngine/engine/html_parser_stub.cpp
)
target_include_directories(zepra_engine_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/source/zepraEngine
    ${PROJECT_SOURCE_DIR}/source/integration/include
    ${PROJECT_SOURCE_DIR}/source/integration
)
target_link_libraries(zepra_engine_tests
    GTest::gtest
    GTest::gtest_main
)
if(NOT WIN32)
    target_link_libraries(zepra_engine_tests pthread)
endif()
add_test(NAME ZepraEngineTests COMMAND zepra_engine_tests)

# =============================================================================
# NXMedia: demuxers, decoders, canPlayType, the player (fixtures in test/media)
# =============================================================================
if(TARGET nxmedia)
    add_executable(nxmedia_tests nxmedia_tests.cpp)
    target_link_libraries(nxmedia_tests nxmedia GTest::gtest GTest::gtest_main)
    target_compile_definitions(nxmedia_tests PRIVATE NXMEDIA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/media")
    add_test(NAME NxMediaTests COMMAND nxmedia_tests)
    set_tests_properties(NxMediaTests PROPERTIES ENVIRONMENT "NXAUDIO_BACKEND=null")
    # the same tests as if FFmpeg weren't installed
    add_test(NAME NxMediaTestsWithoutFfmpeg COMMAND nxmedia_tests)
    set_tests_properties(NxMediaTestsWithoutFfmpeg PROPERTIES ENVIRONMENT "NXAUDIO_BACKEND=null;NXMEDIA_NO_AVCODEC=1")
endif()

# What pages keep and share, as the browser gives it (page_services_for_tests.hpp)
if(TARGET webcore)
    add_library(page_services_for_tests STATIC
                ${PROJECT_SOURCE_DIR}/source/integration/broker/frame_registry.cpp
                ${PROJECT_SOURCE_DIR}/source/integration/broker/storage_key.cpp
                ${PROJECT_SOURCE_DIR}/source/integration/broker/storage_broker.cpp
                ${PROJECT_SOURCE_DIR}/source/integration/broker/idb_broker.cpp
                ${PROJECT_SOURCE_DIR}/source/integration/broker/platform_broker.cpp
                ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp)
    target_include_directories(page_services_for_tests PUBLIC ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(page_services_for_tests PUBLIC webcore networking)

    add_executable(storage_broker_tests storage_broker_tests.cpp idb_broker_tests.cpp platform_broker_tests.cpp)
    target_link_libraries(storage_broker_tests page_services_for_tests GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(storage_broker_tests pthread)
    endif()
    add_test(NAME StorageBrokerTests COMMAND storage_broker_tests)
endif()

# =============================================================================
# WebCore layout tests (default styles, presentational hints, tables)
# =============================================================================
if(TARGET webcore)
    add_executable(webcore_layout_tests webcore_layout_tests.cpp)
    target_link_libraries(webcore_layout_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_layout_tests pthread)
    endif()
    add_test(NAME WebCoreLayoutTests COMMAND webcore_layout_tests)

    # Selectors, nesting, @supports, @scope and values as pages write them
    add_executable(css_language_tests css_language_tests.cpp)
    target_link_libraries(css_language_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(css_language_tests pthread)
    endif()
    add_test(NAME CssLanguageTests COMMAND css_language_tests)

    # <audio>/<video> for page scripts (NXMedia behind HTMLMediaElement)
    # (with the browser's player for its picture-in-picture windows)
    add_executable(webcore_media_tests webcore_media_tests.cpp ${PROJECT_SOURCE_DIR}/UI/browser/media_controls.cpp)
    target_include_directories(webcore_media_tests PRIVATE ${PROJECT_SOURCE_DIR}/UI/browser)
    target_link_libraries(webcore_media_tests webcore GTest::gtest GTest::gtest_main)
    target_compile_definitions(webcore_media_tests PRIVATE MEDIA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/media")
    if(NOT WIN32)
        target_link_libraries(webcore_media_tests pthread)
    endif()
    add_test(NAME WebCoreMediaTests COMMAND webcore_media_tests)

    # Page scripts and the DOM: live wrappers, mutations, events
    add_executable(webcore_dom_bindings_tests webcore_dom_bindings_tests.cpp)
    target_link_libraries(webcore_dom_bindings_tests page_services_for_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_dom_bindings_tests pthread)
    endif()
    add_test(NAME WebCoreDomBindingsTests COMMAND webcore_dom_bindings_tests)
    # The same tests with a verify collection at every task boundary (beta
    # plan step 1.4c): a swept wrapper or DOM object reached again aborts
    add_test(NAME WebCoreDomBindingsTestsGCVerify COMMAND webcore_dom_bindings_tests)
    set_tests_properties(WebCoreDomBindingsTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    # And with real collections at every boundary, each checked against a
    # full mark: a store without its write barrier aborts
    add_test(NAME WebCoreDomBindingsTestsGCCheck COMMAND webcore_dom_bindings_tests)
    set_tests_properties(WebCoreDomBindingsTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # Dedicated workers: messages, structured clone, errors, terminate, importScripts
    add_executable(webcore_worker_tests webcore_worker_tests.cpp)
    target_link_libraries(webcore_worker_tests page_services_for_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_worker_tests pthread)
    endif()
    add_test(NAME WebCoreWorkerTests COMMAND webcore_worker_tests)
    add_test(NAME WebCoreWorkerTestsGCVerify COMMAND webcore_worker_tests)
    set_tests_properties(WebCoreWorkerTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    add_test(NAME WebCoreWorkerTestsGCCheck COMMAND webcore_worker_tests)
    set_tests_properties(WebCoreWorkerTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # The frames of a page: window relations, WindowProxy across origins, postMessage, sandbox
    add_executable(webcore_frames_tests webcore_frames_tests.cpp)
    target_link_libraries(webcore_frames_tests page_services_for_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_frames_tests pthread)
    endif()
    add_test(NAME WebCoreFramesTests COMMAND webcore_frames_tests)
    # Objects of several pages in one heap: again with checked collections
    add_test(NAME WebCoreFramesTestsGCVerify COMMAND webcore_frames_tests)
    set_tests_properties(WebCoreFramesTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    add_test(NAME WebCoreFramesTestsGCCheck COMMAND webcore_frames_tests)
    set_tests_properties(WebCoreFramesTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # BroadcastChannel, Web Locks, CompressionStream, navigator.clipboard/storage/permissions/onLine,
    # structuredClone({ transfer }): the hub, the codec, and pages and workers from script
    add_executable(webcore_platform_apis_tests webcore_platform_apis_tests.cpp)
    target_link_libraries(webcore_platform_apis_tests page_services_for_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_platform_apis_tests pthread)
    endif()
    add_test(NAME WebCorePlatformApisTests COMMAND webcore_platform_apis_tests)
    add_test(NAME WebCorePlatformApisTestsGCVerify COMMAND webcore_platform_apis_tests)
    set_tests_properties(WebCorePlatformApisTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    add_test(NAME WebCorePlatformApisTestsGCCheck COMMAND webcore_platform_apis_tests)
    set_tests_properties(WebCorePlatformApisTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # Structured-serialized values as bytes: every kind, what the reader refuses, hostile input
    add_executable(clone_codec_tests clone_codec_tests.cpp)
    target_link_libraries(clone_codec_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(clone_codec_tests pthread)
    endif()
    add_test(NAME CloneCodecTests COMMAND clone_codec_tests)
    # (the fuzzers make too many tasks for a collection at each)
    add_test(NAME CloneCodecTestsGCVerify COMMAND clone_codec_tests --gtest_filter=-CloneCodecFuzz.*)
    set_tests_properties(CloneCodecTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    add_test(NAME CloneCodecTestsGCCheck COMMAND clone_codec_tests --gtest_filter=-CloneCodecFuzz.*)
    set_tests_properties(CloneCodecTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # Server-sent events and beacons: the event-stream parser, EventSource, navigator.sendBeacon
    add_executable(webcore_eventsource_tests webcore_eventsource_tests.cpp)
    target_link_libraries(webcore_eventsource_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_eventsource_tests pthread)
    endif()
    add_test(NAME WebCoreEventSourceTests COMMAND webcore_eventsource_tests)
    add_test(NAME WebCoreEventSourceTestsGCVerify COMMAND webcore_eventsource_tests)
    set_tests_properties(WebCoreEventSourceTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    add_test(NAME WebCoreEventSourceTestsGCCheck COMMAND webcore_eventsource_tests)
    set_tests_properties(WebCoreEventSourceTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # crypto.subtle: the algorithms against published vectors, SubtleCrypto and CryptoKey in pages and workers
    add_executable(webcore_webcrypto_tests webcore_webcrypto_tests.cpp)
    target_link_libraries(webcore_webcrypto_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_webcrypto_tests pthread)
    endif()
    add_test(NAME WebCoreWebCryptoTests COMMAND webcore_webcrypto_tests)
    add_test(NAME WebCoreWebCryptoTestsGCVerify COMMAND webcore_webcrypto_tests)
    set_tests_properties(WebCoreWebCryptoTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")

    # WebSocket: the protocol against a loopback server, the script interface in pages and workers
    add_executable(webcore_websocket_tests webcore_websocket_tests.cpp)
    target_link_libraries(webcore_websocket_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_websocket_tests pthread)
    endif()
    add_test(NAME WebCoreWebSocketTests COMMAND webcore_websocket_tests)
    add_test(NAME WebCoreWebSocketTestsGCVerify COMMAND webcore_websocket_tests)
    set_tests_properties(WebCoreWebSocketTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    add_test(NAME WebCoreWebSocketTestsGCCheck COMMAND webcore_websocket_tests)
    set_tests_properties(WebCoreWebSocketTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # indexedDB: the store, and from script keys, key paths, transactions, cursors, indexes, versions, two pages, the disk
    add_executable(webcore_indexeddb_tests webcore_indexeddb_tests.cpp)
    target_link_libraries(webcore_indexeddb_tests page_services_for_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_indexeddb_tests pthread)
    endif()
    add_test(NAME WebCoreIndexedDbTests COMMAND webcore_indexeddb_tests)
    add_test(NAME WebCoreIndexedDbTestsGCVerify COMMAND webcore_indexeddb_tests)
    set_tests_properties(WebCoreIndexedDbTestsGCVerify PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1")
    add_test(NAME WebCoreIndexedDbTestsGCCheck COMMAND webcore_indexeddb_tests)
    set_tests_properties(WebCoreIndexedDbTestsGCCheck PROPERTIES
        ENVIRONMENT "ZEPRA_GC_CHECK=1;ZEPRA_GC_STRESS=1")

    # Media queries: parsing and matching, @media rules as the viewport changes, matchMedia()
    add_executable(webcore_media_query_tests webcore_media_query_tests.cpp)
    target_link_libraries(webcore_media_query_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_media_query_tests pthread)
    endif()
    add_test(NAME WebCoreMediaQueryTests COMMAND webcore_media_query_tests)

    # @font-face: descriptor parsing and the faces CSSEngine hands the font loader
    add_executable(webcore_font_face_rule_tests webcore_font_face_rule_tests.cpp)
    target_link_libraries(webcore_font_face_rule_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_font_face_rule_tests pthread)
    endif()
    add_test(NAME WebCoreFontFaceRuleTests COMMAND webcore_font_face_rule_tests)

    # CSS custom properties: var() substitution, inheritance, cycles, the cascade, getComputedStyle()
    add_executable(webcore_custom_property_tests webcore_custom_property_tests.cpp)
    target_link_libraries(webcore_custom_property_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_custom_property_tests pthread)
    endif()
    add_test(NAME WebCoreCustomPropertyTests COMMAND webcore_custom_property_tests)

    # Web fonts: Zepra's own inflate (DEFLATE/zlib/gzip) and WOFF unpacking
    add_executable(webcore_web_font_decoder_tests webcore_web_font_decoder_tests.cpp)
    target_link_libraries(webcore_web_font_decoder_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_web_font_decoder_tests pthread)
    endif()
    add_test(NAME WebCoreWebFontDecoderTests COMMAND webcore_web_font_decoder_tests)

    # Web fonts end to end: @font-face sources downloaded, decoded, registered and matched
    add_executable(webcore_web_font_loader_tests webcore_web_font_loader_tests.cpp)
    target_link_libraries(webcore_web_font_loader_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_web_font_loader_tests pthread)
    endif()
    add_test(NAME WebCoreWebFontLoaderTests COMMAND webcore_web_font_loader_tests)

    # Brotli: Zepra's own decoder against the reference encoder (WOFF2, Content-Encoding: br)
    add_executable(webcore_brotli_tests webcore_brotli_tests.cpp)
    target_link_libraries(webcore_brotli_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_brotli_tests pthread)
    endif()
    add_test(NAME WebCoreBrotliTests COMMAND webcore_brotli_tests)

    # :hover / :active / :focus forced by DevTools, alongside the real interaction state
    add_executable(webcore_forced_pseudo_tests webcore_forced_pseudo_tests.cpp)
    target_link_libraries(webcore_forced_pseudo_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_forced_pseudo_tests pthread)
    endif()
    add_test(NAME WebCoreForcedPseudoTests COMMAND webcore_forced_pseudo_tests)

    # CSS @import: parsing, loading through the engine's fetcher, media queries, cascade order
    add_executable(webcore_css_import_tests webcore_css_import_tests.cpp)
    target_link_libraries(webcore_css_import_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_css_import_tests pthread)
    endif()
    add_test(NAME WebCoreCssImportTests COMMAND webcore_css_import_tests)

    # Fonts for CSS text: family lists, generic families, weight and style
    add_executable(webcore_font_matching_tests webcore_font_matching_tests.cpp)
    target_link_libraries(webcore_font_matching_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_font_matching_tests pthread)
    endif()
    add_test(NAME WebCoreFontMatchingTests COMMAND webcore_font_matching_tests)

    # Keys, typing, focus and forms: control values, key/input/focus/change/submit
    # events, click activation, and the browser's platform-key to DOM-key mapping
    add_executable(webcore_user_input_tests webcore_user_input_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/page_keys.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/select_popup.cpp)
    target_include_directories(webcore_user_input_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/source/integration ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(webcore_user_input_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_user_input_tests pthread)
    endif()
    add_test(NAME WebCoreUserInputTests COMMAND webcore_user_input_tests)

    # alert/confirm/prompt answered by a test driver, pop-up bookkeeping,
    # window.open and its WindowProxy, navigator.userActivation, the denied
    # permission APIs and beforeunload
    add_executable(js_dialog_tests js_dialog_test.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/js_dialogs.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/user_activation.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/text_fit.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/text_field.cpp)
    target_include_directories(js_dialog_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/source/integration ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(js_dialog_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(js_dialog_tests pthread)
    endif()
    add_test(NAME JsDialogTests COMMAND js_dialog_tests)

    # The DevTools Console: value previews, console methods, console helpers
    add_executable(webcore_console_format_tests webcore_console_format_tests.cpp)
    target_link_libraries(webcore_console_format_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(webcore_console_format_tests pthread)
    endif()
    add_test(NAME WebCoreConsoleFormatTests COMMAND webcore_console_format_tests)

    # The DevTools Rules pane: matched rules, cascade winners, inherited rules, switched-off declarations
    add_executable(devtools_style_rules_tests devtools_style_rules_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/style_rules.cpp)
    target_include_directories(devtools_style_rules_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(devtools_style_rules_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(devtools_style_rules_tests pthread)
    endif()
    add_test(NAME DevToolsStyleRulesTests COMMAND devtools_style_rules_tests)

    # The DevTools Storage tab: localStorage/sessionStorage rows, the cookies a host is sent
    add_executable(devtools_storage_tests devtools_storage_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/storage_view.cpp)
    target_include_directories(devtools_storage_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(devtools_storage_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(devtools_storage_tests pthread)
    endif()
    add_test(NAME DevToolsStorageTests COMMAND devtools_storage_tests)

    # The DevTools debugger: breakpoints, a paused script's stack and variables, and a page that waits
    add_executable(devtools_debugger_tests devtools_debugger_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/debugger_view.cpp)
    target_include_directories(devtools_debugger_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(devtools_debugger_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(devtools_debugger_tests pthread)
    endif()
    add_test(NAME DevToolsDebuggerTests COMMAND devtools_debugger_tests)

    # The DevTools text field: caret, selection and editing keys over UTF-8 text
    add_executable(devtools_text_field_tests devtools_text_field_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/text_field.cpp)
    target_include_directories(devtools_text_field_tests PRIVATE
                               ${PROJECT_SOURCE_DIR}/source/integration
                               ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(devtools_text_field_tests GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(devtools_text_field_tests pthread)
    endif()
    add_test(NAME DevToolsTextFieldTests COMMAND devtools_text_field_tests)

    # The keyboard shortcut table: exact modifiers, reserved/repeat rules, Cmd on macOS
    add_executable(shortcuts_tests shortcuts_test.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/shortcuts.cpp)
    target_include_directories(shortcuts_tests PRIVATE
                               ${PROJECT_SOURCE_DIR}/source/integration
                               ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(shortcuts_tests GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(shortcuts_tests pthread)
    endif()
    add_test(NAME ShortcutsTests COMMAND shortcuts_tests)

    # The address bar: caret, selection, undo, Escape, inline completion, drop-down rows
    add_executable(address_field_tests address_field_test.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/address_field.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/address_suggest.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/text_field.cpp)
    target_include_directories(address_field_tests PRIVATE
                               ${PROJECT_SOURCE_DIR}/source/integration
                               ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(address_field_tests GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(address_field_tests pthread)
    endif()
    add_test(NAME AddressFieldTests COMMAND address_field_tests)

    # The pop-up menu (placement at the window edges, keyboard, rows that run)
    # and what the page, tab, address bar and bookmark menus hold
    add_executable(context_menu_tests context_menu_test.cpp
                   ${PROJECT_SOURCE_DIR}/source/webCore/browser/mouse_handler.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/context_menu_builder.cpp)
    target_include_directories(context_menu_tests PRIVATE
                               ${PROJECT_SOURCE_DIR}/source/integration
                               ${PROJECT_SOURCE_DIR}/source/webCore
                               ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(context_menu_tests GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(context_menu_tests pthread)
    endif()
    add_test(NAME ContextMenuTests COMMAND context_menu_tests)

    # Site icons (ICO directories, embedded PNGs, BMP/DIB with masks, choosing
    # a <link rel=icon>, the cache) and UTF-8-safe cutting of titles
    add_executable(favicon_tests favicon_test.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/favicons.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/text_fit.cpp
                   ${PROJECT_SOURCE_DIR}/source/webCore/browser/svg_raster.cpp)
    target_include_directories(favicon_tests PRIVATE
                               ${PROJECT_SOURCE_DIR}/source/integration
                               ${PROJECT_SOURCE_DIR}/source/webCore)
    target_link_libraries(favicon_tests GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(favicon_tests pthread)
    endif()
    add_test(NAME FaviconTests COMMAND favicon_tests)

    # The DevTools markup view: attribute, text and HTML edits with undo, delete, duplicate,
    # Copy CSS Selector, Copy outerHTML, markup search, and the lifetime of removed nodes
    add_executable(devtools_dom_edit_tests devtools_dom_edit_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/dom_edit.cpp)
    target_include_directories(devtools_dom_edit_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(devtools_dom_edit_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(devtools_dom_edit_tests pthread)
    endif()
    add_test(NAME DevToolsDomEditTests COMMAND devtools_dom_edit_tests)

    # window.getComputedStyle(): resolved values from the CSS engine, read-only declarations
    add_executable(computed_style_tests computed_style_tests.cpp)
    target_link_libraries(computed_style_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(computed_style_tests pthread)
    endif()
    add_test(NAME ComputedStyleTests COMMAND computed_style_tests)

    # Style memory: shared computed styles and custom-property maps, compact declarations
    add_executable(style_sharing_tests style_sharing_tests.cpp)
    target_link_libraries(style_sharing_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(style_sharing_tests pthread)
    endif()
    add_test(NAME StyleSharingTests COMMAND style_sharing_tests)

    # Layout geometry for page scripts: element boxes, getBoundingClientRect, offset*, client*, scrolling
    add_executable(layout_geometry_tests layout_geometry_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/webCore/browser/layout_geometry.cpp)
    target_link_libraries(layout_geometry_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(layout_geometry_tests pthread)
    endif()
    add_test(NAME LayoutGeometryTests COMMAND layout_geometry_tests)
    # The cache behind the page fonts: what closed pages leave is freed
    add_executable(stamped_cache_tests stamped_cache_tests.cpp)
    target_include_directories(stamped_cache_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(stamped_cache_tests GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(stamped_cache_tests pthread)
    endif()
    add_test(NAME StampedCacheTests COMMAND stamped_cache_tests)
    # The fonts of page text: one per face, size and look, however they are asked for
    if(USE_NXRENDER AND UNIX)
        add_executable(page_fonts_tests page_fonts_tests.cpp)
        target_include_directories(page_fonts_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration ${ZEPRA_TEXT_INCLUDE_DIRS})
        target_link_libraries(page_fonts_tests webcore ${ZEPRA_TEXT_LINK_LIBRARIES} GTest::gtest GTest::gtest_main pthread)
        add_test(NAME PageFontsTests COMMAND page_fonts_tests)
        # Fonts and time zones a page process loads before its sandbox
        add_executable(font_files_tests font_files_tests.cpp)
        target_include_directories(font_files_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration ${ZEPRA_TEXT_INCLUDE_DIRS})
        target_link_libraries(font_files_tests webcore ${ZEPRA_TEXT_LINK_LIBRARIES} GTest::gtest GTest::gtest_main pthread)
        add_test(NAME FontFilesTests COMMAND font_files_tests)
    endif()
    # The DevTools Network panel: filter terms, Headers, Response lines, Timings, text bodies kept
    add_executable(devtools_network_tests devtools_network_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/network_details.cpp)
    target_include_directories(devtools_network_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/source/integration
        ${PROJECT_SOURCE_DIR}/source/webCore)
    target_link_libraries(devtools_network_tests networking GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(devtools_network_tests pthread)
    endif()
    add_test(NAME DevToolsNetworkTests COMMAND devtools_network_tests)

    # The DevTools Console input: editor, unfinished input, autocomplete query and ranking, output filter
    add_executable(devtools_console_input_tests devtools_console_input_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/devtools/console_input.cpp)
    target_include_directories(devtools_console_input_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(devtools_console_input_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(devtools_console_input_tests pthread)
    endif()
    add_test(NAME DevToolsConsoleInputTests COMMAND devtools_console_input_tests)

    # Hostile input for the HTML, CSS and JavaScript parsers (hangs, stack overflows)
    add_executable(parser_robustness_tests parser_robustness_tests.cpp)
    target_link_libraries(parser_robustness_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(parser_robustness_tests pthread)
    endif()
    add_test(NAME ParserRobustnessTests COMMAND parser_robustness_tests)
    # A regression here is a hang: fail instead of stalling the CI job
    set_tests_properties(ParserRobustnessTests PROPERTIES TIMEOUT 120)

    # SVG rasterizing (nanosvg + rewrite pass) for <img>, inline <svg> and icons
    add_executable(svg_raster_tests svg_raster_tests.cpp)
    target_link_libraries(svg_raster_tests webcore GTest::gtest GTest::gtest_main)
    target_compile_definitions(svg_raster_tests PRIVATE ZEPRA_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    add_test(NAME SvgRasterTests COMMAND svg_raster_tests)
endif()

# =============================================================================
# ZepraScript Tests
# =============================================================================
add_subdirectory(zeprascript)

# The browser's page loader: fetch pool, incremental <style>/<link> sheets
if(TARGET webcore)
    add_executable(integration_loader_tests integration_loader_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/fetch_pool.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/page_styles.cpp)
    target_include_directories(integration_loader_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(integration_loader_tests webcore GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(integration_loader_tests pthread)
    endif()
    add_test(NAME IntegrationLoaderTests COMMAND integration_loader_tests)
endif()

# The browser's own data: settings, search engines, bookmarks, history, downloads
add_executable(browser_user_data_tests browser_user_data_tests.cpp browser_account_tests.cpp download_fetch_tests.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/user_data.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/crash_log.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/downloads.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/download_fetch.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/updater.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/account.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/page_selection.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/page_find.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/site_info.cpp)
target_include_directories(browser_user_data_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration
                           ${PROJECT_SOURCE_DIR}/source/webCore)
target_link_libraries(browser_user_data_tests networking GTest::gtest GTest::gtest_main nxjson nxcrypto)
# site_info.cpp uses OpenSSL directly. Homebrew's OpenSSL is not on the default
# include path on macOS, so take the headers from the imported targets when they exist
if(TARGET OpenSSL::SSL)
    target_link_libraries(browser_user_data_tests OpenSSL::SSL OpenSSL::Crypto)
else()
    target_include_directories(browser_user_data_tests PRIVATE ${OPENSSL_INCLUDE_DIRS})
    target_link_libraries(browser_user_data_tests ${OPENSSL_LIBRARIES})
endif()
if(WIN32)
    target_link_libraries(browser_user_data_tests ws2_32)   # the sockets of NXNet's HTTP client
else()
    target_link_libraries(browser_user_data_tests pthread)
endif()
add_test(NAME BrowserUserDataTests COMMAND browser_user_data_tests)

# Transient and sticky user activation, the script navigation rate limit
add_executable(user_activation_tests user_activation_test.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/user_activation.cpp)
target_include_directories(user_activation_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(user_activation_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(user_activation_tests pthread)
endif()
add_test(NAME UserActivationTests COMMAND user_activation_tests)

# The tab strip's speaker, the autoplay policy, where picture-in-picture windows go
add_executable(tab_audio_tests tab_audio_tests.cpp ${PROJECT_SOURCE_DIR}/source/integration/tab_audio.cpp)
target_include_directories(tab_audio_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration
                           ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
target_link_libraries(tab_audio_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(tab_audio_tests pthread)
endif()
add_test(NAME TabAudioTests COMMAND tab_audio_tests)

# Which background tabs are unloaded to free memory
add_executable(tab_unload_tests tab_unload_tests.cpp ${PROJECT_SOURCE_DIR}/source/integration/tab_unload.cpp)
target_include_directories(tab_unload_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(tab_unload_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(tab_unload_tests pthread)
endif()
add_test(NAME TabUnloadTests COMMAND tab_unload_tests)

# Sessions: the session file with Back/Forward stacks, closed tabs, the start page data
add_executable(session_store_tests session_store_test.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/session_store.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/user_data.cpp)
target_include_directories(session_store_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(session_store_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(session_store_tests pthread)
endif()
add_test(NAME SessionStoreTests COMMAND session_store_tests)

# The browser's look: layouts, colours, the start page's clock and wallpaper
add_executable(appearance_tests appearance_test.cpp ${PROJECT_SOURCE_DIR}/source/integration/appearance.cpp)
target_include_directories(appearance_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_compile_definitions(appearance_tests PRIVATE ZEPRA_TEST_RESOURCES="${PROJECT_SOURCE_DIR}/resources")
target_link_libraries(appearance_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(appearance_tests pthread)
endif()
add_test(NAME AppearanceTests COMMAND appearance_tests)

# Zepra packs: the manifest, what it may not do, the rules, the Extensions page
add_executable(packs_tests packs_test.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/packs.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/appearance.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/session_store.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/user_data.cpp)
target_include_directories(packs_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_compile_definitions(packs_tests PRIVATE ZEPRA_TEST_RESOURCES="${PROJECT_SOURCE_DIR}/resources")
target_link_libraries(packs_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(packs_tests pthread)
endif()
add_test(NAME PacksTests COMMAND packs_tests)

# Recovery mode (NeolyxOS Rescue): the temporary profile and the start page banner
if(NOT WIN32)
    add_executable(recovery_mode_tests recovery_mode_test.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/recovery_mode.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/user_data.cpp)
    target_include_directories(recovery_mode_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(recovery_mode_tests GTest::gtest GTest::gtest_main pthread)
    add_test(NAME RecoveryModeTests COMMAND recovery_mode_tests)
endif()

# The browser's image loader: one fetch per URL, failures remembered, cancelled boxes left alone
if(TARGET webcore AND TARGET nxrender AND TARGET networking)
    add_executable(lazy_image_loader_tests lazy_image_loader_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/webCore/browser/lazy_image_loader.cpp
                   ${PROJECT_SOURCE_DIR}/source/webCore/browser/svg_raster.cpp
                   ${PROJECT_SOURCE_DIR}/source/webCore/browser/image_texture_cache.cpp)
    target_include_directories(lazy_image_loader_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/source/webCore/browser
        ${PROJECT_SOURCE_DIR}/source/nxrender-cpp)
    target_link_libraries(lazy_image_loader_tests webcore nxrender networking GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(lazy_image_loader_tests pthread)
    endif()
    add_test(NAME LazyImageLoaderTests COMMAND lazy_image_loader_tests)
endif()

# =============================================================================
# Browser crash tests: each page in crashtest/ is loaded in the real browser on
# a private Xvfb display (skipped where Xvfb is not installed)
# =============================================================================
if(TARGET zepra_browser AND UNIX AND NOT APPLE)
    foreach(page image_loads_across_rebuild malformed_values)
        add_test(NAME BrowserCrash.${page}
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/crashtest/run_page.sh
                         $<TARGET_FILE:zepra_browser> ${CMAKE_CURRENT_SOURCE_DIR}/crashtest/${page}.html 12)
        set_tests_properties(BrowserCrash.${page} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    endforeach()
    # Web security rules in the real browser against local servers (also needs python3)
    foreach(rule cookies redirect_host broker broker_pages broker_answers streams frame_documents storage tab_sandbox viewers body_limit)
        add_test(NAME BrowserSecurity.${rule}
                 COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/securitytest/${rule}_test.py $<TARGET_FILE:zepra_browser>)
        set_tests_properties(BrowserSecurity.${rule} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK xvfb_harness)
    endforeach()
    # Pages in processes of their own (ZEPRA_SITE_ISOLATION=1; skipped where there are none)
    add_test(NAME BrowserSecurity.isolation
             COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/securitytest/isolation_test.py $<TARGET_FILE:zepra_browser>)
    set_tests_properties(BrowserSecurity.isolation PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK xvfb_harness)
    # Where the real browser puts boxes that only it builds
    foreach(page form_controls style_reads)
        add_test(NAME BrowserLayout.${page}
                 COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/layouttest/${page}_test.py $<TARGET_FILE:zepra_browser>)
        set_tests_properties(BrowserLayout.${page} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK xvfb_harness)
    endforeach()
    # Which pages that came from a form a background tab may drop
    add_test(NAME BrowserLayout.tab_unload
             COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/layouttest/tab_unload_test.py $<TARGET_FILE:zepra_browser>)
    set_tests_properties(BrowserLayout.tab_unload PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200 RESOURCE_LOCK xvfb_harness)
    # <iframe> and <frame>: loading, origins, sandbox, cookies, painting and input
    add_test(NAME BrowserLayout.frames
             COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/layouttest/frames_test.py $<TARGET_FILE:zepra_browser>)
    set_tests_properties(BrowserLayout.frames PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK xvfb_harness)
endif()

# =============================================================================
# NeolyxOS port, phase 1 (docs/neolyxos/PORTING.md): the OS layer, DNS
# packets, the software renderer, the headless platform and the NeolyxOS
# window backend against a fake libnxwindow; then the smoke program, the
# packaging script and the linker script / ELF checker
# =============================================================================
if(TARGET nxsoft_neolyx)
    add_executable(neolyx_port_tests
        neolyx/neolyx_port_tests.cpp
        neolyx/nxwindow_mock.cpp
        neolyx/fake_neolyx_os.cpp)
    set_source_files_properties(neolyx/fake_neolyx_os.cpp PROPERTIES COMPILE_DEFINITIONS ZEPRA_FAKE_OS_NEOLYX=1)
    target_include_directories(neolyx_port_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/neolyx)
    target_compile_definitions(neolyx_port_tests PRIVATE ZEPRA_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(neolyx_port_tests nxsoft_neolyx zepra_start_scene GTest::gtest GTest::gtest_main pthread)
    add_test(NAME NeolyxPortTests COMMAND neolyx_port_tests)

    # The smoke program, headless: draws the start scene, checks its pixels,
    # writes the frame and prints the line NeolyxOS's qemu_run.sh looks for
    add_test(NAME NeolyxSoftSmoke
             COMMAND zepra-soft-smoke --backend=headless --frames-dir=${CMAKE_CURRENT_BINARY_DIR}/neolyx-smoke --smoke)
    set_tests_properties(NeolyxSoftSmoke PROPERTIES PASS_REGULAR_EXPRESSION "RESULT: PASS")
    # The same with a scripted resize and close: the event loop path
    add_test(NAME NeolyxSoftSmokeEvents
             COMMAND zepra-soft-smoke --backend=headless --frames-dir=${CMAKE_CURRENT_BINARY_DIR}/neolyx-events
                     --events=${CMAKE_CURRENT_SOURCE_DIR}/neolyx/resize_close.events)
    set_tests_properties(NeolyxSoftSmokeEvents PROPERTIES PASS_REGULAR_EXPRESSION "RESULT: PASS" TIMEOUT 30)

    add_test(NAME NeolyxPackageScript
             COMMAND bash ${PROJECT_SOURCE_DIR}/tools/neolyx/test_package_app.sh ${CMAKE_CURRENT_BINARY_DIR}/neolyx-package-test)
    # No new direct OS calls outside zepra::os (allowlist only shrinks)
    add_test(NAME NeolyxOsIsolationLint COMMAND bash ${PROJECT_SOURCE_DIR}/tools/neolyx/check_os_isolation.sh)
    add_test(NAME NeolyxLinkerScript
             COMMAND bash ${PROJECT_SOURCE_DIR}/tools/neolyx/test_linker_script.sh ${CMAKE_CURRENT_BINARY_DIR}/neolyx-ld-test)

    # Our copy of the libnxwindow declarations against the SDK's, when the
    # NeolyxOS tree is available (-DNEOLYXOS_ROOT=...)
    set(NEOLYXOS_ROOT "" CACHE PATH "NeolyxOS source tree, for the ABI check (optional)")
    if(NEOLYXOS_ROOT AND EXISTS "${NEOLYXOS_ROOT}/sdk/nxwindow/nxwindow.h")
        add_test(NAME NeolyxNxwindowAbiCheck
                 COMMAND bash ${PROJECT_SOURCE_DIR}/tools/neolyx/nxwindow_abi_check.sh ${NEOLYXOS_ROOT}
                         ${CMAKE_CURRENT_BINARY_DIR}/neolyx-abi)
    endif()
endif()

# Release 1 performance: frame scheduling, ZEPRA_LOG, the fetch pool's done hook
add_executable(browser_perf_tests browser_perf_tests.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/frame_scheduler.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/zepra_log.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/fetch_pool.cpp)
target_include_directories(browser_perf_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration
                           ${PROJECT_SOURCE_DIR}/source/webCore)
target_link_libraries(browser_perf_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(browser_perf_tests pthread)
endif()
add_test(NAME BrowserPerfTests COMMAND browser_perf_tests)

# Release 1 caches: the HTTP cache (freshness, revalidation, no-store, disk)
# and the image texture cache (budget, closed tabs, downscaling)
add_executable(http_cache_test http_cache_test.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/http_cache_glue.cpp
               ${PROJECT_SOURCE_DIR}/source/webCore/browser/image_texture_cache.cpp)
target_include_directories(http_cache_test PRIVATE ${PROJECT_SOURCE_DIR}/source/integration
                           ${PROJECT_SOURCE_DIR}/source/webCore)
target_link_libraries(http_cache_test GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(http_cache_test pthread)
endif()
add_test(NAME HttpCacheTests COMMAND http_cache_test)

# Release 1 security: URL resolution, origins, the scheme gate, mixed content,
# forbidden headers, CORS, Referer/Origin, the address bar and error pages
add_executable(security_policy_test security_policy_test.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp)
target_include_directories(security_policy_test PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(security_policy_test networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(security_policy_test pthread)
endif()
add_test(NAME SecurityPolicyTests COMMAND security_policy_test)

# How much of a response body the browser holds, and Content-Encoding within that
add_executable(response_body_tests response_body_tests.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/response_body.cpp
               ${PROJECT_SOURCE_DIR}/source/webCore/core/brotli.cpp
               ${PROJECT_SOURCE_DIR}/source/webCore/core/inflate.cpp)
target_include_directories(response_body_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration
                           ${PROJECT_SOURCE_DIR}/source/webCore)
target_link_libraries(response_body_tests GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(response_body_tests pthread)
endif()
add_test(NAME ResponseBodyTests COMMAND response_body_tests)

# Which pages may be shown in a frame: X-Frame-Options and CSP
add_executable(frame_policy_test frame_policy_test.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/frame_policy.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp)
target_include_directories(frame_policy_test PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(frame_policy_test networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(frame_policy_test pthread)
endif()
add_test(NAME FramePolicyTests COMMAND frame_policy_test)

# The documents' tokens, and what a page may ask for and have through the
# network, document and cookie broker
add_executable(net_broker_tests net_broker_tests.cpp document_broker_tests.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/broker/frame_registry.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/broker/net_broker.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/broker/document_broker.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/broker/response_filter.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/broker/cookie_broker.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/frame_policy.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp)
target_include_directories(net_broker_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(net_broker_tests networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(net_broker_tests pthread)
endif()
add_test(NAME NetBrokerTests COMMAND net_broker_tests)

# The connections of WebSocket and EventSource: whose they are, what they may
# reach, and that they end with their document; also under a real page
if(TARGET webcore)
    add_executable(stream_broker_tests stream_broker_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/broker/frame_registry.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/broker/net_broker.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/broker/response_filter.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/broker/cookie_broker.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/broker/stream_broker.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp)
    target_include_directories(stream_broker_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
    target_link_libraries(stream_broker_tests webcore networking GTest::gtest GTest::gtest_main)
    if(NOT WIN32)
        target_link_libraries(stream_broker_tests pthread)
    endif()
    add_test(NAME StreamBrokerTests COMMAND stream_broker_tests)
endif()

# Another site's answers that were asked for without CORS: ORB, nosniff, CORP
add_executable(response_filter_tests response_filter_tests.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/broker/response_filter.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp)
target_include_directories(response_filter_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(response_filter_tests networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(response_filter_tests pthread)
endif()
add_test(NAME ResponseFilterTests COMMAND response_filter_tests)

# The steps back() and forward() take through a tab's page and its frames
add_executable(joint_history_test joint_history_test.cpp
               ${PROJECT_SOURCE_DIR}/source/integration/joint_history.cpp)
target_include_directories(joint_history_test PRIVATE ${PROJECT_SOURCE_DIR}/source/integration)
target_link_libraries(joint_history_test GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(joint_history_test pthread)
endif()
add_test(NAME JointHistoryTests COMMAND joint_history_test)

# The persistent cookie file (attributes kept, 0600, atomic) and the HSTS store
add_executable(cookie_store_hsts_test cookie_store_hsts_test.cpp)
target_link_libraries(cookie_store_hsts_test networking GTest::gtest GTest::gtest_main)
if(NOT WIN32)
    target_link_libraries(cookie_store_hsts_test pthread)
endif()
add_test(NAME CookieStoreHstsTests COMMAND cookie_store_hsts_test)

# Site isolation (Linux): the messages, channels and launcher between the
# browser and a page process. Both programs start themselves again as the child.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(ZEPRA_IPC_SOURCES
        ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc/message.cpp
        ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc/channel.cpp
        ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc/rpc.cpp
        ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc/shared_memory.cpp
        ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc/process_launcher.cpp)
    add_executable(ipc_tests ipc_tests.cpp ${ZEPRA_IPC_SOURCES})
    target_include_directories(ipc_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc)
    target_link_libraries(ipc_tests GTest::gtest pthread)
    add_test(NAME IpcTests COMMAND ipc_tests)
    set_tests_properties(IpcTests PROPERTIES TIMEOUT 300)

    # What those messages say
    add_executable(page_messages_tests page_messages_tests.cpp
                   ${PROJECT_SOURCE_DIR}/source/page_process/page_messages.cpp
                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc/message.cpp)
    target_include_directories(page_messages_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/page_process
                               ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc)
    target_link_libraries(page_messages_tests GTest::gtest GTest::gtest_main pthread)
    add_test(NAME PageMessagesTests COMMAND page_messages_tests)

    # The page process sandbox: every refused operation is tried in a real child
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        add_executable(page_process_sandbox_tests page_process_sandbox_tests.cpp ${ZEPRA_IPC_SOURCES}
                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/page_process_sandbox.cpp
                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/syscall_filter.cpp
                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/landlock.cpp)
        target_include_directories(page_process_sandbox_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc
                                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox)
        # UBSan's vptr check makes a pipe to test addresses; the sandbox refuses
        # that and the sanitizer then ends the child
        target_compile_options(page_process_sandbox_tests PRIVATE -fno-sanitize=vptr)
        target_link_libraries(page_process_sandbox_tests GTest::gtest pthread)
        add_test(NAME PageProcessSandboxTests COMMAND page_process_sandbox_tests)
        set_tests_properties(PageProcessSandboxTests PROPERTIES TIMEOUT 300)

        # Painting inside that sandbox, with the frames in shared memory
        add_executable(offscreen_sandbox_tests offscreen_sandbox_tests.cpp ${ZEPRA_IPC_SOURCES}
                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/page_process_sandbox.cpp
                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/syscall_filter.cpp
                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/landlock.cpp)
        target_include_directories(offscreen_sandbox_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/nxrender-cpp
                                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc
                                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox)
        target_compile_options(offscreen_sandbox_tests PRIVATE -fno-sanitize=vptr)   # as above
        target_link_libraries(offscreen_sandbox_tests nxrender GTest::gtest Freetype::Freetype z GL X11 pthread ${CMAKE_DL_LIBS})
        add_test(NAME OffscreenSandboxTests COMMAND offscreen_sandbox_tests)
        set_tests_properties(OffscreenSandboxTests PROPERTIES TIMEOUT 300)

        # The page's side of the pipes, and the start of a page process
        if(TARGET webcore AND USE_NXRENDER)
            add_executable(page_client_tests page_client_tests.cpp ${ZEPRA_IPC_SOURCES}
                           ${PROJECT_SOURCE_DIR}/source/page_process/page_messages.cpp
                           ${PROJECT_SOURCE_DIR}/source/page_process/page_client.cpp
                           ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_process/page_platform.cpp
                           ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_process/page_start.cpp
                           ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/page_process_sandbox.cpp
                           ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/syscall_filter.cpp
                           ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/landlock.cpp
                           ${PROJECT_SOURCE_DIR}/source/integration/frame_policy.cpp
                           ${PROJECT_SOURCE_DIR}/source/integration/security_policy.cpp
                           ${PROJECT_SOURCE_DIR}/source/integration/media_environment.cpp)
            target_include_directories(page_client_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/page_process
                                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc
                                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_process
                                       ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox
                                       ${PROJECT_SOURCE_DIR}/source/integration ${PROJECT_SOURCE_DIR}/source/nxrender-cpp
                                       ${ZEPRA_TEXT_INCLUDE_DIRS})
            target_compile_options(page_client_tests PRIVATE -fno-sanitize=vptr)   # as above
            target_link_libraries(page_client_tests webcore networking nxrender ${ZEPRA_TEXT_LINK_LIBRARIES} GTest::gtest
                                  Freetype::Freetype z GL X11 pthread ${CMAKE_DL_LIBS})
            add_test(NAME PageClientTests COMMAND page_client_tests)
            set_tests_properties(PageClientTests PROPERTIES TIMEOUT 300)
        endif()
    endif()
endif()

# The browser's side of a page process: a hostile one, played by the test on
# the other ends of the pipes (Linux on x86-64, as the page process itself)
if(TARGET page_services_for_tests AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_executable(remote_page_tests remote_page_tests.cpp ${ZEPRA_IPC_SOURCES}
                   ${PROJECT_SOURCE_DIR}/source/page_process/page_messages.cpp
                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_host/page_ends.cpp
                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/page_process_sandbox.cpp
                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/syscall_filter.cpp
                   ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox/landlock.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/broker/cookie_broker.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/fetch_pool.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/frame_policy.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/page_address.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/page_calls.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/page_connection.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/page_io.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/page_picture.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/remote_page.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/remote_page_news.cpp
                   ${PROJECT_SOURCE_DIR}/source/integration/user_activation.cpp)
    target_compile_definitions(remote_page_tests PRIVATE ZEPRA_PAGE_PROCESS)
    target_include_directories(remote_page_tests PRIVATE ${PROJECT_SOURCE_DIR}/source/page_process
                               ${PROJECT_SOURCE_DIR}/source/nxrender-cpp
                               ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/ipc
                               ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_host
                               ${PROJECT_SOURCE_DIR}/source/platform/src/os/linux/page_sandbox)
    target_link_libraries(remote_page_tests page_services_for_tests GTest::gtest GTest::gtest_main pthread)
    add_test(NAME RemotePageTests COMMAND remote_page_tests)
    set_tests_properties(RemotePageTests PROPERTIES TIMEOUT 300)

    # The same with the real program as the page process, over a site in memory
    if(TARGET zepra_browser AND USE_NXRENDER)
        get_target_property(ZEPRA_REMOTE_PAGE_SOURCES remote_page_tests SOURCES)
        list(REMOVE_ITEM ZEPRA_REMOTE_PAGE_SOURCES remote_page_tests.cpp)
        add_executable(page_process_child_tests page_process_child_tests.cpp ${ZEPRA_REMOTE_PAGE_SOURCES}
                       ${PROJECT_SOURCE_DIR}/source/integration/broker/net_broker.cpp
                       ${PROJECT_SOURCE_DIR}/source/integration/broker/document_broker.cpp
                       ${PROJECT_SOURCE_DIR}/source/integration/broker/response_filter.cpp)
        target_compile_definitions(page_process_child_tests PRIVATE ZEPRA_PAGE_PROCESS
                                   ZEPRA_BROWSER_PROGRAM="$<TARGET_FILE:zepra_browser>"
                                   ZEPRA_TEST_FOLDER="${CMAKE_CURRENT_SOURCE_DIR}")
        get_target_property(ZEPRA_REMOTE_PAGE_FOLDERS remote_page_tests INCLUDE_DIRECTORIES)
        target_include_directories(page_process_child_tests PRIVATE ${ZEPRA_REMOTE_PAGE_FOLDERS})
        target_link_libraries(page_process_child_tests page_services_for_tests nxmedia GTest::gtest GTest::gtest_main z pthread)
        # The program's build is not this one's: the test says the program's
        target_link_options(page_process_child_tests PRIVATE LINKER:--wrap=_ZN5Zepra11PageProcess7buildIdB5cxx11Ev)
        add_dependencies(page_process_child_tests zepra_browser)
        add_test(NAME PageProcessChildTests COMMAND page_process_child_tests)
        set_tests_properties(PageProcessChildTests PROPERTIES TIMEOUT 300)
    endif()
endif()
