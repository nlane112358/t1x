cmake_minimum_required(VERSION 3.25)
project(ibkr_strategy LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(CTest)
option(STRATEGY_BUILD_RUNNER "Build the strategy_runner daemon executable" ON)

find_package(Boost 1.81 REQUIRED COMPONENTS system)
find_package(nlohmann_json 3.10 REQUIRED)
find_package(spdlog REQUIRED)
find_package(Threads REQUIRED)

add_library(strategy_core STATIC
    src/types.cpp
    src/ipc_client.cpp
    src/indicator.cpp
    src/kalman.cpp
    src/backtest.cpp
    src/registry.cpp
    src/engine.cpp
    src/strategies/sma_crossover.cpp
    src/strategies/kalman_indicator.cpp
    src/strategies/adaptive_trend.cpp
    src/strategies/bayesian_momentum.cpp
    src/strategies/vol_managed_reversion.cpp)
target_include_directories(strategy_core PUBLIC include)
target_link_libraries(strategy_core PUBLIC
    Boost::system
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Threads::Threads)
target_compile_options(strategy_core PRIVATE -Wall -Wextra -Wpedantic)

if(STRATEGY_BUILD_RUNNER)
    add_executable(strategy_runner
        src/main.cpp)
    target_link_libraries(strategy_runner PRIVATE
        strategy_core)
    target_compile_options(strategy_runner PRIVATE -Wall -Wextra -Wpedantic)

    install(TARGETS strategy_runner RUNTIME DESTINATION bin)
endif()

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    include(GoogleTest)

    add_executable(strategy_tests
        tests/test_types.cpp
        tests/test_registry.cpp
        tests/test_engine.cpp
        tests/test_sma_strategy.cpp
        tests/test_kalman_and_backtest.cpp
        tests/test_adaptive_kalman.cpp
        tests/test_bayesian_momentum.cpp
        tests/test_ipc_client.cpp)
    target_include_directories(strategy_tests PRIVATE tests)
    target_link_libraries(strategy_tests PRIVATE
        strategy_core
        GTest::gtest_main)
    target_compile_options(strategy_tests PRIVATE -Wall -Wextra -Wpedantic)
    gtest_discover_tests(strategy_tests)
endif()
