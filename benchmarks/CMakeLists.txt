# Benchmarks: off by default (HS_BUILD_BENCHMARKS). Build with the `bench` preset,
# which is a Release build; numbers from Debug builds are meaningless.

include(FetchContent)

# Pinned Google Benchmark release, fetched at configure time.
FetchContent_Declare(googlebenchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.9.1.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SYSTEM)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googlebenchmark)

add_executable(hs_micro_benchmarks micro_benchmarks.cpp)
target_link_libraries(hs_micro_benchmarks PRIVATE hs::core benchmark::benchmark)
hs_set_warnings(hs_micro_benchmarks)

# Load-test servers (scripts/bench.sh drives them with wrk).
if(NOT HS_NETWORKING_BACKEND STREQUAL "none")
    add_executable(hs_bench_server bench_server.cpp)
    target_include_directories(hs_bench_server PRIVATE ${PROJECT_SOURCE_DIR}/examples/common)
    target_link_libraries(hs_bench_server PRIVATE hs::core)
    hs_set_warnings(hs_bench_server)

    if(UNIX)
        add_executable(hs_threaded_server threaded_server.cpp)
        target_include_directories(hs_threaded_server PRIVATE ${PROJECT_SOURCE_DIR}/examples/common)
        target_link_libraries(hs_threaded_server PRIVATE hs::core)
        hs_set_warnings(hs_threaded_server)
    endif()
endif()
