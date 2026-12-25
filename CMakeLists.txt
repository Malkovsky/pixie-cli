cmake_minimum_required(VERSION 3.18)
project(pixie_cli VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PIXIE_CLI_TESTS "Build pixie-cli tests" ON)
option(PIXIE_CLI_BENCHMARKS "Build standalone archive benchmarks" OFF)
option(ENABLE_ADDRESS_SANITIZER "Enable AddressSanitizer" OFF)

include(FetchContent)

# Keep Pixie and all of its optional build products out of this application.
set(PIXIE_TESTS OFF CACHE BOOL "" FORCE)
set(PIXIE_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(PIXIE_THIRD_PARTY_BACKENDS OFF CACHE BOOL "" FORCE)
set(PIXIE_DIAGNOSTICS OFF CACHE BOOL "" FORCE)
set(PIXIE_DOCS OFF CACHE BOOL "" FORCE)
set(PIXIE_COVERAGE OFF CACHE BOOL "" FORCE)
set(PIXIE_SOURCE_DIR "$ENV{PIXIE_SOURCE_DIR}" CACHE PATH "Optional local Pixie checkout")
if(PIXIE_SOURCE_DIR)
    set(FETCHCONTENT_SOURCE_DIR_PIXIE "${PIXIE_SOURCE_DIR}")
endif()
FetchContent_Declare(
    pixie
    GIT_REPOSITORY https://github.com/Malkovsky/pixie.git
    GIT_TAG v${PROJECT_VERSION}
    GIT_SHALLOW TRUE
    GIT_SUBMODULES ""
)

set(CLI11_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(CLI11_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CLI11_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CLI11_BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    CLI11
    GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
    GIT_TAG v2.6.2
)

set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "" FORCE)
set(SIMDJSON_ENABLE_THREADS ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    simdjson
    GIT_REPOSITORY https://github.com/simdjson/simdjson.git
    GIT_TAG v4.6.6
)

FetchContent_MakeAvailable(pixie CLI11 simdjson)

# Core v1.2.0 generates its BP and DFUDS lookup tables at compile time.
target_compile_options(pixie INTERFACE
    "$<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-fconstexpr-steps=8388608>")

set(default_profile "")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    set(default_profile sse2)
endif()
set(PIXIE_CPU_PROFILE "${default_profile}" CACHE STRING "Linux x86-64 release profile, or empty for custom compiler flags")
if(PIXIE_CPU_PROFILE)
    if(NOT default_profile)
        message(FATAL_ERROR "Release CPU profiles require Linux x86-64")
    endif()
    set(pixie_profile "${PIXIE_CPU_PROFILE}")
    if(NOT pixie_profile MATCHES "^(sse2|avx2|x86-64-v3|avx512-full)$")
        message(FATAL_ERROR "Unknown release CPU profile: ${pixie_profile}")
    endif()
    include("${pixie_SOURCE_DIR}/cmake/PixieCpuProfiles.cmake")
    pixie_cpu_profile_flags(pixie_profile_flags "${pixie_profile}")
    add_library(pixie_cpu STATIC src/cpu_profile.cpp)
    target_compile_options(pixie_cpu PRIVATE -march=x86-64 -fno-lto)
    target_compile_definitions(pixie_cpu PUBLIC PIXIE_CLI_PROFILE="${pixie_profile}")
    add_executable(pixie_cpu_probe src/cpu_probe.cpp)
    target_link_libraries(pixie_cpu_probe PRIVATE pixie_cpu)
    target_compile_options(pixie_cpu_probe PRIVATE -march=x86-64 -fno-lto)
endif()

execute_process(COMMAND git rev-parse HEAD WORKING_DIRECTORY "${pixie_SOURCE_DIR}"
                OUTPUT_VARIABLE pixie_revision OUTPUT_STRIP_TRAILING_WHITESPACE
                RESULT_VARIABLE revision_error)
if(revision_error)
    message(FATAL_ERROR "Cannot identify Pixie core checkout")
endif()
if(PIXIE_SOURCE_DIR OR FETCHCONTENT_SOURCE_DIR_PIXIE)
    execute_process(COMMAND git diff --quiet -- include WORKING_DIRECTORY "${pixie_SOURCE_DIR}"
                    RESULT_VARIABLE pixie_dirty)
    if(pixie_dirty)
        string(APPEND pixie_revision "-dirty")
    endif()
endif()
add_library(pixie_cli_core STATIC src/application.cpp src/tree_commands.cpp)
# The pinned core release predates the forest model API.
if(EXISTS "${pixie_SOURCE_DIR}/include/pixie/decision_tree/model.h")
    target_sources(pixie_cli_core PRIVATE src/forest_commands.cpp src/forest_import.cpp src/forest_npy.cpp src/forest_mcp.cpp)
    target_compile_definitions(pixie_cli_core PUBLIC PIXIE_CLI_FOREST)
endif()
if(TARGET pixie_cpu)
    target_link_libraries(pixie_cli_core PUBLIC pixie_cpu)
    target_compile_options(pixie_cli_core PRIVATE ${pixie_profile_flags})
endif()
target_include_directories(
    pixie_cli_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(
    pixie_cli_core
    PUBLIC
        CLI11::CLI11
        simdjson
        pixie::pixie
)
target_compile_definitions(
    pixie_cli_core
    PUBLIC
        PIXIE_CLI_VERSION="${PROJECT_VERSION}"
        PIXIE_CLI_PIXIE_REVISION="${pixie_revision}"
)
target_compile_options(pixie_cli_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(pixie_cli src/main.cpp)
if(TARGET pixie_cpu)
    target_compile_options(pixie_cli PRIVATE -march=x86-64 -fno-lto)
endif()
set_target_properties(pixie_cli PROPERTIES OUTPUT_NAME pixie)
target_link_libraries(pixie_cli PRIVATE pixie_cli_core)

if(PIXIE_CLI_BENCHMARKS)
    find_library(
        PIXIE_CLI_ZSTD_LIBRARY
        NAMES zstd libzstd.so.1 zstd.so.1
        REQUIRED
    )
    add_executable(
        pixie_archive_bench
        src/benchmarks/archive_benchmark_main.cpp
        src/benchmarks/archive_read_benchmark.cpp
        src/benchmarks/zstd_random_access_archive.cpp
    )
    set_target_properties(
        pixie_archive_bench PROPERTIES OUTPUT_NAME pixie-archive-bench)
    target_compile_definitions(pixie_archive_bench PRIVATE PIXIE_CLI_VERSION="${PROJECT_VERSION}")
    target_link_libraries(
        pixie_archive_bench PRIVATE ${PIXIE_CLI_ZSTD_LIBRARY} pixie::pixie)
    add_dependencies(pixie_archive_bench pixie_cli)
    target_compile_options(
        pixie_archive_bench PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(ENABLE_ADDRESS_SANITIZER)
    set(pixie_cli_sanitized_targets pixie_cli_core pixie_cli)
    if(PIXIE_CLI_BENCHMARKS)
        list(APPEND pixie_cli_sanitized_targets pixie_archive_bench)
    endif()
    foreach(target IN LISTS pixie_cli_sanitized_targets)
        target_compile_options(
            ${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address)
    endforeach()
endif()

include(GNUInstallDirs)
install(TARGETS pixie_cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if(PIXIE_CLI_TESTS OR PIXIE_CLI_BENCHMARKS)
    enable_testing()
endif()

if(PIXIE_CLI_TESTS)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.17.0
    )
    FetchContent_MakeAvailable(googletest)
    include(GoogleTest)

    add_executable(pixie_cli_tests src/tests/application_tests.cpp)
    if(pixie_profile_flags)
        target_compile_options(pixie_cli_tests PRIVATE ${pixie_profile_flags})
    endif()
    target_link_libraries(pixie_cli_tests PRIVATE gtest_main pixie_cli_core)
    target_compile_options(pixie_cli_tests PRIVATE -Wall -Wextra -Wpedantic)
    if(ENABLE_ADDRESS_SANITIZER)
        target_compile_options(
            pixie_cli_tests PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(pixie_cli_tests PRIVATE -fsanitize=address)
    endif()
    gtest_discover_tests(pixie_cli_tests DISCOVERY_MODE PRE_TEST)

    add_test(NAME pixie_cli_help COMMAND pixie_cli --help)
    add_test(NAME pixie_cli_version COMMAND pixie_cli --version)
endif()

if(PIXIE_CLI_BENCHMARKS)
    add_test(
        NAME pixie_archive_bench_smoke
        COMMAND sh
                ${CMAKE_CURRENT_SOURCE_DIR}/src/benchmarks/archive_benchmark_smoke.sh
                $<TARGET_FILE:pixie_archive_bench>
                $<TARGET_FILE:pixie_cli>
    )
endif()
