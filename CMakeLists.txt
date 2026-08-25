cmake_minimum_required(VERSION 3.18)
project(pixie_cli VERSION 0.1.0 LANGUAGES CXX)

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
FetchContent_Declare(
    pixie
    GIT_REPOSITORY https://github.com/Malkovsky/pixie.git
    GIT_TAG e260247a280bfc32cc82db06f5fc4f3bff075ed2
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

add_library(pixie_cli_core STATIC src/application.cpp)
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
        PIXIE_CLI_PIXIE_REVISION="e260247a280bfc32cc82db06f5fc4f3bff075ed2"
)
target_compile_options(pixie_cli_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(pixie_cli src/main.cpp)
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
        src/benchmarks/zstd_random_access_archive.cpp
    )
    set_target_properties(
        pixie_archive_bench PROPERTIES OUTPUT_NAME pixie-archive-bench)
    target_link_libraries(
        pixie_archive_bench PRIVATE ${PIXIE_CLI_ZSTD_LIBRARY})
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
    )
endif()
