# Copyright (c) 2025 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
# =============================================================================
# ZepraScript Tests — Global Test Directory
# =============================================================================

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

# =============================================================================
# Unit Tests
# =============================================================================
set(ZEPRASCRIPT_UNIT_TEST_SOURCES
    unit/value_tests.cpp
    unit/number_conversion_tests.cpp
    unit/lexer_tests.cpp
    unit/parser_tests.cpp
    unit/vm_tests.cpp
    unit/gc_tests.cpp
    unit/gc_cell_tests.cpp
    unit/cell_blocks_tests.cpp
    unit/property_table_tests.cpp
    unit/builtin_tests.cpp
    unit/object_property_tests.cpp
    unit/array_tests.cpp
    unit/typed_array_tests.cpp
    unit/url_tests.cpp
    unit/wasm_tests.cpp
    unit/zeprascript_comprehensive_tests.cpp
    unit/async_tests.cpp
    unit/class_tests.cpp
    unit/zir_tests.cpp
    unit/runtime_tests.cpp
    unit/RuntimeTests.cpp
    unit/JITTests.cpp
    unit/WASMTests.cpp
    unit/sandbox_tests.cpp
    unit/robustness_tests.cpp
    unit/stress_tests.cpp
    unit/browser_integration_tests.cpp
    unit/generator_tests.cpp
    unit/vm_stress_test.cpp
    unit/gc_concurrent_stress_test.cpp
    unit/jit_stress_test.cpp
    unit/syntax_p0_tests.cpp
    unit/early_error_tests.cpp
    unit/syntax_error_tests.cpp
    unit/regexp_syntax_tests.cpp
    unit/regexp_tests.cpp
    unit/language_gaps_tests.cpp
    unit/real_library_tests.cpp
    unit/native_recursion_tests.cpp
    unit/engine_memory_tests.cpp
    unit/lazy_compile_tests.cpp
    unit/source_code_tests.cpp
    unit/bytecode_flush_tests.cpp
    unit/debugger_tests.cpp
    unit/uninitialized_binding_tests.cpp
    unit/vm_stack_tests.cpp
    unit/iterator_helpers_tests.cpp
    unit/intl_tests.cpp
    unit/realm_tests.cpp
    unit/muted_errors_tests.cpp
)

add_executable(zeprascript-unit-tests ${ZEPRASCRIPT_UNIT_TEST_SOURCES})

target_link_libraries(zeprascript-unit-tests
    PRIVATE
        zepra-core
        GTest::gtest
        GTest::gtest_main
)

target_include_directories(zeprascript-unit-tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/source/zepraScript
)

include(GoogleTest)
# Listing the tests gets 5 s by default, which a busy CI machine can miss (the
# first start of a new .exe is slow on Windows)
gtest_discover_tests(zeprascript-unit-tests DISCOVERY_TIMEOUT 60)

# =============================================================================
# Integration Tests
# =============================================================================
set(ZEPRASCRIPT_INTEGRATION_TEST_SOURCES
    integration/module_tests.cpp
    integration/promise_tests.cpp
    integration/fetch_tests.cpp
    integration/indexeddb_tests.cpp
    integration/browser_vm_integration_test.cpp
    integration/js_execution_test.cpp
    integration/completion_value_test.cpp
    integration/script_context_test.cpp
    integration/canvas_bindings_test.cpp
    integration/webgl_bindings_test.cpp
    integration/conformance_test.cpp
)

add_executable(zeprascript-integration-tests ${ZEPRASCRIPT_INTEGRATION_TEST_SOURCES})

target_link_libraries(zeprascript-integration-tests
    PRIVATE
        zepra-core
        webcore
        nxhttp
        networking
        nxbase
        GTest::gtest
        GTest::gtest_main
)
if(WIN32)
    target_link_libraries(zeprascript-integration-tests PRIVATE
        ${OPENSSL_LIBRARIES} ws2_32)
elseif(APPLE)
    target_link_libraries(zeprascript-integration-tests PRIVATE
        ${OPENSSL_LIBRARIES})
else()
    target_link_libraries(zeprascript-integration-tests PRIVATE
        ssl crypto pthread)
endif()

target_include_directories(zeprascript-integration-tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/source/zepraScript
        ${PROJECT_SOURCE_DIR}/source/webCore
        ${PROJECT_SOURCE_DIR}/source/nxrender-cpp
)

target_compile_definitions(zeprascript-integration-tests
    PRIVATE
        SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)

gtest_discover_tests(zeprascript-integration-tests DISCOVERY_TIMEOUT 60)

# GC verify corpus (beta plan step 1.4b): async/await, generators, closures
# and promises with a verify collection at every task boundary; a swept cell
# that is used or reached again aborts
if(TARGET zepra-repl)
    add_test(NAME GCVerifyCorpus
             COMMAND zepra-repl ${CMAKE_CURRENT_SOURCE_DIR}/gc/verify_corpus.js)
    set_tests_properties(GCVerifyCorpus PROPERTIES
        ENVIRONMENT "ZEPRA_GC_VERIFY=1;ZEPRA_GC_STRESS=1"
        PASS_REGULAR_EXPRESSION "gc corpus: [0-9]+ passed, 0 failed"
        FAIL_REGULAR_EXPRESSION "GC verify\\]|FAIL ")

    # An uncaught error has to be reported by name and message, not as
    # [object Object], and has to make the process exit non-zero: that is how
    # a script runner (tools/test262, a shell script) tells a run that failed
    # from one that finished.
    add_test(NAME ReplReportsUncaughtErrors
             COMMAND zepra-repl ${CMAKE_CURRENT_SOURCE_DIR}/repl/uncaught_error.js)
    set_tests_properties(ReplReportsUncaughtErrors PROPERTIES
        PASS_REGULAR_EXPRESSION "Uncaught TypeError: Cannot read properties of undefined"
        FAIL_REGULAR_EXPRESSION "never reached|\\[object Object\\]")

    add_test(NAME ReplExitsNonZeroOnUncaughtError
             COMMAND zepra-repl ${CMAKE_CURRENT_SOURCE_DIR}/repl/uncaught_error.js)
    set_tests_properties(ReplExitsNonZeroOnUncaughtError PROPERTIES WILL_FAIL TRUE)

    add_test(NAME ReplNamesAnErrorByItsConstructor
             COMMAND zepra-repl ${CMAKE_CURRENT_SOURCE_DIR}/repl/constructor_named_error.js)
    set_tests_properties(ReplNamesAnErrorByItsConstructor PROPERTIES
        PASS_REGULAR_EXPRESSION "Uncaught Test262Error: the thing under test is wrong")

    add_test(NAME ReplExitsZeroOnACleanRun
             COMMAND zepra-repl ${CMAKE_CURRENT_SOURCE_DIR}/repl/clean_exit.js)
    set_tests_properties(ReplExitsZeroOnACleanRun PROPERTIES
        FAIL_REGULAR_EXPRESSION "Uncaught|error")
endif()
