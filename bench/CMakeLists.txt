# Benchmarks (opt-in: LEDGERCORE_BUILD_BENCHMARKS). Results and how they
# were taken are in docs/benchmarks.md. CI only smoke-runs these (tiny
# durations, through CTest) to keep them building and working: shared CI
# runners are too noisy for their numbers to mean anything.
include(FetchContent)

if (POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

# Google Benchmark, pinned to a release by SHA-256. Only the library is
# built: not its tests (which would fetch GoogleTest again), not its
# install rules, and not with its own -Werror.
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_Declare(ledgercore_benchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.10.0.tar.gz
    URL_HASH SHA256=acc5c7c0fbed855c4aaa2d7c3c36fb82b0c15c28f4e151e3f679c2fc0aa404af
    SYSTEM
)
FetchContent_MakeAvailable(ledgercore_benchmark)

# In-memory engine costs.
add_executable(ledgercore_engine_benchmarks EngineBenchmarks.cpp)
set_target_properties(ledgercore_engine_benchmarks PROPERTIES OUTPUT_NAME ledgercore-engine-benchmarks)
target_link_libraries(ledgercore_engine_benchmarks
    PRIVATE
        benchmark::benchmark
        ledgercore_trialbalance
        ledgercore_persistence
        ledgercore_warnings
)
ledgercore_target_warnings(ledgercore_engine_benchmarks)

# Durable throughput and latency under concurrent clients.
add_executable(ledgercore_loadgen LoadGenerator.cpp)
set_target_properties(ledgercore_loadgen PROPERTIES OUTPUT_NAME ledgercore-loadgen)
# The raw-sync ceiling uses the same file primitive the log does.
target_include_directories(ledgercore_loadgen PRIVATE ${PROJECT_SOURCE_DIR}/src/persistence/src)
find_package(Threads REQUIRED)
target_link_libraries(ledgercore_loadgen PRIVATE Threads::Threads ledgercore_warnings)
if (LEDGERCORE_BUILD_SERVER)
    # The server's logic brings the service with it.
    target_compile_definitions(ledgercore_loadgen PRIVATE LEDGERCORE_LOADGEN_HTTP)
    target_link_libraries(ledgercore_loadgen PRIVATE ledgercore_server_logic ledgercore_third_party_httplib)
else()
    target_link_libraries(ledgercore_loadgen PRIVATE ledgercore_service)
endif()
ledgercore_target_warnings(ledgercore_loadgen)

if (LEDGERCORE_BUILD_TESTS)
    set(smoke_dir ${CMAKE_CURRENT_BINARY_DIR}/smoke)
    file(MAKE_DIRECTORY ${smoke_dir})
    add_test(NAME LedgerCoreBench.engine.smoke
        COMMAND ledgercore_engine_benchmarks --benchmark_min_time=0.001s --benchmark_filter=/1000$|^BM_Post|^BM_Submit)
    add_test(NAME LedgerCoreBench.loadgen.sync.smoke
        COMMAND ledgercore_loadgen --target sync --dir ${smoke_dir} --seconds 0.2 --warmup 0)
    add_test(NAME LedgerCoreBench.loadgen.service.smoke
        COMMAND ledgercore_loadgen --target service --clients 1,4 --dir ${smoke_dir} --seconds 0.2 --warmup 0)
    if (LEDGERCORE_BUILD_SERVER)
        add_test(NAME LedgerCoreBench.loadgen.http.smoke
            COMMAND ledgercore_loadgen --target http --clients 1,4 --dir ${smoke_dir} --seconds 0.2 --warmup 0)
    endif()
endif()
