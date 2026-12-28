# =============================================================================
# ZepraScript Core Engine Library
# =============================================================================

set(ZEPRA_CORE_SOURCES
    # Frontend
    frontend/lexer.cpp
    frontend/parser.cpp
    frontend/regexp_syntax.cpp
    frontend/ast.cpp
    frontend/source_code.cpp
    frontend/syntax_checker.cpp

    # Runtime — Objects
    runtime/objects/value.cpp
    runtime/objects/number_conversion.cpp
    runtime/objects/object.cpp
    runtime/objects/object_operations.cpp
    runtime/objects/property_table.cpp
    runtime/objects/function.cpp
    runtime/objects/symbol.cpp
    runtime/objects/proxy.cpp
    runtime/objects/class_fields.cpp
    runtime/objects/map.cpp
    runtime/objects/set.cpp
    runtime/objects/coercion.cpp
    runtime/objects/native_binding.cpp
    runtime/objects/object_layout.cpp
    runtime/objects/property_storage.cpp
    runtime/objects/reflect_impl.cpp
    runtime/objects/shape_impl.cpp

    # Runtime — Execution
    runtime/execution/vm.cpp
    runtime/execution/crash_handler.cpp
    runtime/execution/environment.cpp
    runtime/execution/global_object.cpp
    runtime/execution/event_loop.cpp
    runtime/execution/eval_impl.cpp
    runtime/execution/execution_context.cpp
    runtime/execution/isolated_global.cpp
    runtime/execution/sandbox.cpp
    runtime/execution/process_memory.cpp
    runtime/execution/scheduler.cpp
    runtime/execution/stack_frame.cpp
    runtime/gc_object_visitor.cpp
    runtime/gc_runtime_bridge.cpp
    runtime/gc_write_barrier.cpp
    runtime/gc_lifecycle_hooks.cpp
    runtime/gc_safepoint_hooks.cpp
    runtime/gc_stats_api.cpp
    runtime/gc_pressure_api.cpp
    runtime/gc_config_api.cpp
    runtime/gc_event_log.cpp
    runtime/gc_vm_allocator.cpp
    runtime/gc_vm_hooks.cpp
    runtime/gc_smart_ram_bridge.cpp
    runtime/gc_tab_lifecycle.cpp

    # Runtime — Builtins API
    runtime/builtins_api/array_builtins.cpp
    runtime/builtins_api/error_builtins.cpp
    runtime/builtins_api/number_builtins.cpp
    runtime/builtins_api/regexp_builtins.cpp
    runtime/builtins_api/string_builtins.cpp

    # Runtime — Async
    runtime/async/promise.cpp
    runtime/async/async.cpp
    runtime/async/async_function.cpp
    runtime/async/iterator.cpp

    # Runtime — Handles
    runtime/handles/module.cpp
    runtime/handles/module_loader.cpp
    runtime/handles/inline_cache.cpp

    # Heap: the garbage collector (heap/heap.hpp)
    heap/cell.cpp
    heap/cell_blocks.cpp
    heap/roots.cpp
    heap/write_barrier.cpp
    heap/marking.cpp
    heap/heap.cpp
    heap/collector.cpp
    heap/incremental.cpp
    heap/finalizer.cpp
    heap/verifier.cpp
    heap/heap_census.cpp

    # Bytecode
    bytecode/bytecode_generator.cpp
    bytecode/debug_table.cpp
    bytecode/opcode.cpp
    bytecode/peephole_optimizer.cpp

    # Interpreter
    interpreter/interpreter.cpp
    interpreter/stack_frame.cpp
    interpreter/bytecode_dispatch.cpp
    interpreter/interpreter_builtins.cpp
    interpreter/interpreter_debug.cpp
    interpreter/interpreter_dispatch.cpp

    # Builtins
    builtins/object_builtins.cpp
    builtins/array.cpp
    builtins/string.cpp
    builtins/unicode_normalization.cpp
    builtins/number.cpp
    builtins/boolean.cpp
    builtins/bigint.cpp
    builtins/disposable_stack.cpp
    builtins/error.cpp
    builtins/global_functions.cpp
    builtins/structured_clone.cpp
    builtins/iterator_helpers.cpp
    builtins/list_iterator.cpp
    builtins/math.cpp
    builtins/date.cpp
    builtins/console.cpp
    builtins/json.cpp
    builtins/map.cpp
    builtins/promise_builtin.cpp
    builtins/set.cpp
    builtins/regexp.cpp
    builtins/symbol.cpp
    builtins/weakmap.cpp
    builtins/weakref.cpp
    builtins/reflect.cpp
    builtins/generator.cpp
    builtins/intl.cpp
    builtins/intl_bindings.cpp
    builtins/intl_datetime.cpp
    builtins/intl_number.cpp
    builtins/intl_text.cpp
    builtins/intl_unicode_data.cpp
    builtins/typed_array.cpp
    builtins/typed_array_prototype.cpp
    builtins/uint8array_text.cpp
    builtins/data_view.cpp
    builtins/temporal.cpp
    builtins/atomics.cpp

    # WebAssembly
    wasm/wasm.cpp
    wasm/WasmValidate.cpp
    wasm/WasmCodeBuffer.cpp
    wasm/WasmBaselineCompile.cpp
    wasm/WasmBaselineOpcodes.cpp
    wasm/WasmBaselineBulkGC.cpp
    wasm/WasmInterpreter.cpp
    wasm/WasmStackManager.cpp
    wasm/WasmSignalHandlers.cpp
    wasm/ZWasmFaultHandler.cpp

    # JIT
    jit/jit_profiler.cpp
    jit/type_profiler.cpp
    jit/baseline_jit.cpp
    jit/osr.cpp
    jit/macro_assembler.cpp
    jit/deoptimizer.cpp
    jit/jit_ir.cpp
    jit/jit_lowering.cpp
    jit/jit_code_gen.cpp
    jit/jit_code_cache.cpp
    jit/jit_inline_cache.cpp
    jit/jit_tier_policy.cpp
    jit/jit_tier_bridge.cpp

    # Zepra Optimizer
    zopt/ZOptGraph.cpp
    zopt/ZOptBuilder.cpp
    zopt/ZOptLowering.cpp
    zopt/ZOptPipeline.cpp

    # Memory
    memory/page_allocator.cpp
    memory/arena_allocator.cpp
    memory/memory_pool.cpp
    memory/object_pool.cpp

    # API
    api/isolate.cpp
    api/local_handle.cpp
    api/script.cpp
    api/value_api.cpp
    api/script_engine.cpp
    api/CryptoAPI.cpp
    api/PerformanceAPI.cpp
    api/TimerAPI.cpp

    # Debugger
    debugger/debug_api.cpp
    debugger/breakpoint_manager.cpp
    debugger/call_stack_info.cpp
    debugger/execution_control.cpp
    debugger/debugger.cpp
    debugger/inspector.cpp
    debugger/profiler.cpp
    debugger/console.cpp

    # Profiler
    profiler/cpu_profiler.cpp
    profiler/heap_profiler.cpp
    profiler/sampling_profiler.cpp
    profiler/timeline.cpp

    # Utils
    utils/platform.cpp
    utils/unicode.cpp
    utils/native_stack.cpp
    utils/string_builder.cpp

    # Host
    host/script_engine.cpp
    host/native_function.cpp

    # Browser
    browser/window.cpp
    browser/document.cpp
    browser/fetch.cpp
    browser/url.cpp
    browser/worker.cpp
    browser/event_system.cpp
    browser/storage_api.cpp
    browser/secure_storage.cpp
    browser/password_vault.cpp
    browser/structured_clone.cpp
    browser/indexeddb.cpp
    browser/service_worker.cpp
    browser/websocket.cpp
    browser/performance.cpp
    browser/console_api.cpp
    browser/devtools.cpp
    # browser/video_bindings.cpp  # TODO: Fix Context API usage

    # Regex Engine
    regex/regex_compiler.cpp
    regex/regex_engine.cpp
    regex/regex_unicode.cpp

    # Threading
    threading/thread_pool.cpp

    # Optimization
    optimization/hidden_class.cpp
    optimization/property_table.cpp
    optimization/inline_cache_opt.cpp
    optimization/speculation.cpp

    # Workers
    workers/WorkerModuleLoader.cpp

    # Modules
    modules/DynamicImport.cpp
    modules/ModuleExecutor.cpp
    modules/ModuleLinker.cpp

    # Exception
    exception/stack_trace.cpp

    # Integration
    integration/VMModuleIntegration.cpp

    # Core (embedder API implementations)
    core/EmbedderAPI.cpp
    core/TaskRunner.cpp
)

# Create core library
add_library(zepra-core STATIC ${ZEPRA_CORE_SOURCES})

# Determine nxhttp path (supports both flattened and include/ layouts)
set(ZEPRA_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
if(EXISTS "${CMAKE_SOURCE_DIR}/source/NXNet/nxhttp/nxhttp.h")
    set(NXHTTP_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/source/NXNet/nxhttp")
    set(NXHTTP_LIB "${CMAKE_SOURCE_DIR}/source/NXNet/nxhttp/build/libnxhttp.a")
elseif(EXISTS "${CMAKE_SOURCE_DIR}/source/NXNet/nxhttp/include")
    set(NXHTTP_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/source/NXNet/nxhttp/include")
    set(NXHTTP_LIB "${CMAKE_SOURCE_DIR}/source/NXNet/nxhttp/build/libnxhttp.a")
elseif(EXISTS "${ZEPRA_SOURCE_ROOT}/nxhttp/nxhttp.h")
    set(NXHTTP_INCLUDE_DIR "${ZEPRA_SOURCE_ROOT}/nxhttp")
    set(NXHTTP_LIB "${ZEPRA_SOURCE_ROOT}/nxhttp/build/libnxhttp.a")
elseif(EXISTS "${ZEPRA_SOURCE_ROOT}/nxhttp/include")
    set(NXHTTP_INCLUDE_DIR "${ZEPRA_SOURCE_ROOT}/nxhttp/include")
    set(NXHTTP_LIB "${ZEPRA_SOURCE_ROOT}/nxhttp/build/libnxhttp.a")
else()
    message(WARNING "nxhttp not found - fetch.cpp will fail to build")
    set(NXHTTP_INCLUDE_DIR "")
    set(NXHTTP_LIB "")
endif()

# Include directories — the engine root itself is the include root
target_include_directories(zepra-core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${NXHTTP_INCLUDE_DIR}
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/..   # Resolves webCore/ includes from context_impl.hpp
)

# Link threading support
find_package(Threads REQUIRED)

target_link_libraries(zepra-core
    PUBLIC
        Threads::Threads
)

if(NXHTTP_LIB AND EXISTS "${NXHTTP_LIB}")
    target_link_libraries(zepra-core PUBLIC ${NXHTTP_LIB})
endif()

if(UNIX AND NOT APPLE)
    target_link_libraries(zepra-core PUBLIC dl)
endif()

# zepra::os, the one place that talks to the operating system
# (source/platform/src/os, docs/neolyxos/PORTING.md). Linux links the zepra_os
# library of source/neolyx (by name: that folder is added after this one).
# Windows and macOS have no zepra_os yet (no os_win32.cpp, and os_posix.cpp
# is built on Linux only): they compile the file calls of zepra/os/fs.h
# through the C++ library, from os_common.cpp. PUBLIC, so webcore and the
# programs that link zepra-core get the headers and the library too.
target_include_directories(zepra-core PUBLIC ${ZEPRA_SOURCE_ROOT}/platform/include)
if(UNIX AND NOT APPLE)
    target_link_libraries(zepra-core PUBLIC zepra_os)
else()
    # One spelling of the path (no ".."), so the property lands on the file
    # the target compiles
    get_filename_component(ZEPRA_OS_COMMON_SOURCE
        "${ZEPRA_SOURCE_ROOT}/platform/src/os/os_common.cpp" ABSOLUTE)
    target_sources(zepra-core PRIVATE ${ZEPRA_OS_COMMON_SOURCE})
    set_source_files_properties(${ZEPRA_OS_COMMON_SOURCE}
        PROPERTIES COMPILE_DEFINITIONS ZEPRA_OS_GENERIC_FILES=1)
endif()

if(WIN32)
    # Windows: Winsock2 for networking (fetch.cpp), advapi32 for crypto APIs
    target_link_libraries(zepra-core PUBLIC ws2_32 advapi32 psapi)
    target_compile_definitions(zepra-core PRIVATE
        _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

target_compile_definitions(zepra-core
    PRIVATE
        ZEPRA_VERSION="${PROJECT_VERSION}"
        ZEPRA_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        ZEPRA_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        ZEPRA_VERSION_PATCH=${PROJECT_VERSION_PATCH}
)

# Tools (REPL, bytecode dumper)
add_subdirectory(tools)
