cmake_minimum_required(VERSION 3.25)

project(fxquorum VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(FXQ_BUILD_TESTS "Build unit and integration tests" ON)
option(FXQ_BUILD_BENCH "Build Google Benchmark targets" OFF)
option(FXQ_WERROR "Treat project warnings as errors" OFF)
set(FXQ_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")

if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    message(FATAL_ERROR
        "AppleClang's libc++ lacks std::jthread. Configure with Homebrew LLVM: "
        "CXX=$(brew --prefix llvm)/bin/clang++ cmake --preset debug")
endif()

find_package(Threads REQUIRED)
find_package(nlohmann_json 3.11 CONFIG REQUIRED)
find_package(Boost 1.83 CONFIG REQUIRED)

add_library(fxq_warnings INTERFACE)
target_compile_options(fxq_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor)
if(FXQ_WERROR)
    target_compile_options(fxq_warnings INTERFACE -Werror)
endif()

if(FXQ_SANITIZE)
    add_compile_options(-fsanitize=${FXQ_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${FXQ_SANITIZE})
    if(APPLE AND FXQ_SANITIZE MATCHES "undefined")
        add_compile_options(-fno-sanitize=function)
    endif()
endif()

add_library(fxq_core
    src/config/config.cpp
    src/clock/clock.cpp
    src/clock/time_format.cpp
    src/pricing/decimal.cpp
    src/pricing/forward.cpp
    src/domain/reason.cpp
    src/domain/events.cpp
    src/feed/decoder.cpp
    src/validation/validator.cpp
    src/provider/tracker.cpp
    src/quorum/policy.cpp
    src/quorum/agreement.cpp
    src/engine/engine.cpp
    src/engine/runner.cpp
    src/feed/live_feed.cpp
)
target_include_directories(fxq_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fxq_core
    PUBLIC nlohmann_json::nlohmann_json Boost::headers Threads::Threads
    PRIVATE fxq_warnings)

add_library(fxq_api
    src/api/views.cpp
    src/api/router.cpp
    src/api/sse.cpp
    src/api/server.cpp
)
target_link_libraries(fxq_api PUBLIC fxq_core PRIVATE fxq_warnings)

find_package(prometheus-cpp CONFIG REQUIRED)

add_library(fxq_telemetry
    src/telemetry/metrics.cpp
    src/telemetry/audit.cpp
    src/telemetry/process.cpp
)
target_link_libraries(fxq_telemetry PUBLIC fxq_api PRIVATE prometheus-cpp::core fxq_warnings)

add_library(fxq_simulation
    src/simulation/scenario.cpp
    src/simulation/generator.cpp
    src/simulation/trace_io.cpp
)
target_link_libraries(fxq_simulation PUBLIC fxq_core PRIVATE fxq_warnings)

add_library(fxq_research
    src/experiment/replay.cpp
    src/experiment/naive.cpp
    src/experiment/evaluate.cpp
)
target_link_libraries(fxq_research PUBLIC fxq_core fxq_simulation PRIVATE fxq_warnings)

add_executable(fxq_simulator apps/simulator/main.cpp)
target_link_libraries(fxq_simulator PRIVATE fxq_simulation fxq_warnings)

add_executable(fxq_experiment apps/experiment/main.cpp)
target_link_libraries(fxq_experiment PRIVATE fxq_research fxq_warnings)

add_executable(fxq_webexport apps/webexport/main.cpp)
target_link_libraries(fxq_webexport PRIVATE fxq_research fxq_warnings)

add_executable(fxq_loadtest apps/loadtest/main.cpp)
target_link_libraries(fxq_loadtest PRIVATE fxq_telemetry fxq_warnings)

add_executable(fxq_replay apps/replay/main.cpp)
target_link_libraries(fxq_replay PRIVATE fxq_research fxq_warnings)

add_executable(fxquorum apps/fxquorum/main.cpp)
target_link_libraries(fxquorum PRIVATE fxq_telemetry fxq_warnings)

if(FXQ_BUILD_TESTS)
    enable_testing()
    find_package(GTest CONFIG REQUIRED)
    include(GoogleTest)
    add_executable(fxq_tests
        tests/unit/config_test.cpp
        tests/unit/clock_test.cpp
        tests/unit/decimal_test.cpp
        tests/unit/decoder_test.cpp
        tests/unit/reason_test.cpp
        tests/unit/validator_test.cpp
        tests/unit/tracker_test.cpp
        tests/unit/quorum_test.cpp
        tests/unit/agreement_test.cpp
        tests/unit/engine_test.cpp
        tests/unit/runner_test.cpp
        tests/unit/forward_test.cpp
        tests/unit/api_test.cpp
        tests/unit/telemetry_test.cpp
        tests/unit/experiment_test.cpp
        tests/integration/server_test.cpp
        tests/integration/scenario_test.cpp
    )
    target_compile_definitions(fxq_tests PRIVATE FXQ_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    target_link_libraries(fxq_tests PRIVATE fxq_telemetry fxq_research fxq_warnings GTest::gtest_main)
    gtest_discover_tests(fxq_tests DISCOVERY_MODE PRE_TEST)
endif()

if(FXQ_BUILD_BENCH)
    find_package(benchmark CONFIG REQUIRED)
    add_executable(fxq_bench
        benchmarks/alloc_counter.cpp
        benchmarks/micro_bench.cpp
        benchmarks/replay_bench.cpp
    )
    target_compile_definitions(fxq_bench PRIVATE FXQ_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_link_libraries(fxq_bench PRIVATE fxq_telemetry fxq_research fxq_warnings benchmark::benchmark_main)
endif()
