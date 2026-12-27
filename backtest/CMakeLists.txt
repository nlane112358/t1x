cmake_minimum_required(VERSION 3.25)
project(t1x_backtest LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(STRATEGY_BUILD_RUNNER OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../strategy"
    "${CMAKE_CURRENT_BINARY_DIR}/strategy_build"
    EXCLUDE_FROM_ALL)

find_package(Python REQUIRED COMPONENTS Interpreter Development.Module)
find_package(pybind11 CONFIG REQUIRED)

pybind11_add_module(_core MODULE
    bindings/module.cpp)
target_link_libraries(_core PRIVATE
    strategy_core)
target_compile_options(_core PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(_core PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/t1x_backtest")
