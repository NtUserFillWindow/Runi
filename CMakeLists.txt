cmake_minimum_required(VERSION 3.24)

project(runi VERSION 0.3.0 LANGUAGES CXX)

option(RUNI_BUILD_TESTS "Build Runi tests" ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(cmake/CompilerWarnings.cmake)
option(RUNI_STATIC_LINK "Statically link MinGW runtimes and SQLite (Windows system DLLs remain dynamic)" ${MINGW})
if(MINGW)
    get_filename_component(RUNI_COMPILER_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(RUNI_TOOLCHAIN_ROOT "${RUNI_COMPILER_BIN_DIR}" DIRECTORY)
    # An explicit archive name is necessary: -static does not turn an already
    # selected libsqlite3.dll.a import library into a static library. Replace
    # cached FindSQLite3 results when switching toolchains or linkage modes.
    if(RUNI_STATIC_LINK)
        set(RUNI_SQLITE_ARCHIVE "${RUNI_TOOLCHAIN_ROOT}/lib/libsqlite3.a")
    else()
        set(RUNI_SQLITE_ARCHIVE "${RUNI_TOOLCHAIN_ROOT}/lib/libsqlite3.dll.a")
    endif()
    if(NOT EXISTS "${RUNI_TOOLCHAIN_ROOT}/include/sqlite3.h" OR NOT EXISTS "${RUNI_SQLITE_ARCHIVE}")
        message(FATAL_ERROR "SQLite headers/archive missing from the selected UCRT64 toolchain: ${RUNI_SQLITE_ARCHIVE}")
    endif()
    set(SQLite3_INCLUDE_DIR "${RUNI_TOOLCHAIN_ROOT}/include" CACHE PATH "SQLite headers from selected toolchain" FORCE)
    set(SQLite3_LIBRARY "${RUNI_SQLITE_ARCHIVE}" CACHE FILEPATH "SQLite archive matching linkage mode" FORCE)
endif()
find_package(SQLite3 REQUIRED)

add_library(runi_core STATIC
    src/agent/agent.cpp
    src/ai/http_provider.cpp
    src/ai/http_stream.cpp
    src/ai/provider.cpp
    src/ai/sse.cpp
    src/ai/types.cpp
    src/client/session_lease.cpp
    src/client/protocol_client.cpp
    src/client/connection.cpp
    src/cli/cli.cpp
    src/cli/startup_config.cpp
    src/core/error.cpp
    src/core/json_codec.cpp
    src/core/json_value.cpp
    src/core/time.cpp
    src/harness/agent_session.cpp
    src/harness/coding_tools.cpp
    src/harness/compaction.cpp
    src/harness/resources.cpp
    src/harness/session.cpp
    src/model/http_client.cpp
    src/protocol/cbor.cpp
    src/protocol/messages.cpp
    src/server/sqlite_backend.cpp
    src/server/protocol_server.cpp
    src/telemetry/telemetry.cpp
    src/tool/process_runner.cpp
    src/tui/application.cpp
    src/tui/controller.cpp
    src/tui/editor.cpp
    src/tui/input.cpp
    src/tui/renderer.cpp
    src/tui/state.cpp
    src/tui/terminal.cpp
)
target_include_directories(runi_core PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(runi_core PUBLIC cxx_std_20)
target_link_libraries(runi_core PUBLIC SQLite::SQLite3)
runi_enable_warnings(runi_core)
if(WIN32)
    target_link_libraries(runi_core PUBLIC winhttp ws2_32)
endif()

add_executable(runi apps/runi_cli/main.cpp)
target_link_libraries(runi PRIVATE runi_core)
runi_enable_warnings(runi)
if(MINGW AND RUNI_STATIC_LINK)
    target_link_options(runi PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# compaction_v1 benchmark: fixture generation, scoring, boundary scenarios and
# the online runner. Kept out of runi_core so production code stays untouched.
add_library(runi_benchmark STATIC
    src/benchmark/sha256.cpp
    src/benchmark/compaction_fixture.cpp
    src/benchmark/compaction_scorer.cpp
    src/benchmark/compaction_boundary.cpp
    src/benchmark/compaction_runner.cpp
    src/benchmark/compaction_report.cpp
)
target_compile_features(runi_benchmark PUBLIC cxx_std_20)
target_link_libraries(runi_benchmark PUBLIC runi_core)
runi_enable_warnings(runi_benchmark)

add_executable(runi_compaction_benchmark apps/runi_benchmark/main.cpp)
target_link_libraries(runi_compaction_benchmark PRIVATE runi_benchmark)
runi_enable_warnings(runi_compaction_benchmark)
if(MINGW AND RUNI_STATIC_LINK)
    target_link_options(runi_compaction_benchmark PRIVATE -static -static-libgcc -static-libstdc++)
endif()

include(CTest)
if(BUILD_TESTING AND RUNI_BUILD_TESTS)
    set(RUNI_TEST_TARGETS
        runi_pi_core_tests
        runi_session_tests
        runi_coding_tool_tests
        runi_http_provider_tests
        runi_agent_session_tests
        runi_protocol_tests
        runi_sqlite_backend_tests
        runi_telemetry_tests
        runi_session_lease_tests
        runi_protocol_message_tests
        runi_protocol_client_tests
        runi_protocol_server_tests
        runi_protocol_connection_tests
        runi_sse_tests
        runi_process_runner_tests
        runi_tui_editor_tests
        runi_tui_state_tests
        runi_tui_renderer_tests
        runi_startup_config_tests
        runi_compaction_tests
        runi_compaction_benchmark_tests
    )
    set(RUNI_TEST_SOURCES
        tests/unit/test_pi_core.cpp
        tests/unit/test_session.cpp
        tests/unit/test_coding_tools.cpp
        tests/unit/test_http_provider.cpp
        tests/unit/test_agent_session.cpp
        tests/unit/test_protocol.cpp
        tests/unit/test_sqlite_backend.cpp
        tests/unit/test_telemetry.cpp
        tests/unit/test_session_lease.cpp
        tests/unit/test_protocol_messages.cpp
        tests/unit/test_protocol_client.cpp
        tests/unit/test_protocol_server.cpp
        tests/unit/test_protocol_connection.cpp
        tests/unit/test_sse.cpp
        tests/unit/test_process_runner.cpp
        tests/unit/test_tui_editor.cpp
        tests/unit/test_tui_state.cpp
        tests/unit/test_tui_renderer.cpp
        tests/unit/test_startup_config.cpp
        tests/unit/test_compaction.cpp
        tests/unit/test_compaction_benchmark.cpp
    )
    list(LENGTH RUNI_TEST_TARGETS RUNI_TEST_COUNT)
    math(EXPR RUNI_TEST_LAST "${RUNI_TEST_COUNT} - 1")
    foreach(INDEX RANGE ${RUNI_TEST_LAST})
        list(GET RUNI_TEST_TARGETS ${INDEX} TARGET_NAME)
        list(GET RUNI_TEST_SOURCES ${INDEX} SOURCE_NAME)
        add_executable(${TARGET_NAME} ${SOURCE_NAME})
        target_link_libraries(${TARGET_NAME} PRIVATE runi_core)
        runi_enable_warnings(${TARGET_NAME})
        if(MINGW AND RUNI_STATIC_LINK)
            target_link_options(${TARGET_NAME} PRIVATE -static -static-libgcc -static-libstdc++)
        endif()
    endforeach()
    # Benchmark tests exercise the benchmark library on top of runi_core.
    target_link_libraries(runi_compaction_benchmark_tests PRIVATE runi_benchmark)
    if(MINGW AND RUNI_STATIC_LINK)
        target_link_options(runi_compaction_benchmark_tests PRIVATE -static -static-libgcc -static-libstdc++)
    endif()
    add_test(NAME runi.pi_core COMMAND runi_pi_core_tests)
    add_test(NAME runi.session COMMAND runi_session_tests)
    add_test(NAME runi.coding_tools COMMAND runi_coding_tool_tests)
    add_test(NAME runi.http_provider COMMAND runi_http_provider_tests)
    add_test(NAME runi.agent_session COMMAND runi_agent_session_tests)
    add_test(NAME runi.protocol COMMAND runi_protocol_tests)
    add_test(NAME runi.sqlite_backend COMMAND runi_sqlite_backend_tests)
    add_test(NAME runi.telemetry COMMAND runi_telemetry_tests)
    add_test(NAME runi.session_lease COMMAND runi_session_lease_tests)
    add_test(NAME runi.protocol_messages COMMAND runi_protocol_message_tests)
    add_test(NAME runi.protocol_client COMMAND runi_protocol_client_tests)
    add_test(NAME runi.protocol_server COMMAND runi_protocol_server_tests)
    add_test(NAME runi.protocol_connection COMMAND runi_protocol_connection_tests)
    add_test(NAME runi.sse COMMAND runi_sse_tests)
    add_test(NAME runi.process_runner COMMAND runi_process_runner_tests)
    add_test(NAME runi.tui_editor COMMAND runi_tui_editor_tests)
    add_test(NAME runi.tui_state COMMAND runi_tui_state_tests)
    add_test(NAME runi.tui_renderer COMMAND runi_tui_renderer_tests)
    add_test(NAME runi.startup_config COMMAND runi_startup_config_tests)
    add_test(NAME runi.compaction COMMAND runi_compaction_tests)
    add_test(NAME runi.compaction_benchmark COMMAND runi_compaction_benchmark_tests)
    add_test(NAME runi.cli_help COMMAND runi --help)
    add_test(NAME runi.cli_version COMMAND runi --version)
endif()

install(TARGETS runi RUNTIME DESTINATION bin)
