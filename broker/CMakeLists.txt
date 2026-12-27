cmake_minimum_required(VERSION 3.25)
project(ibkr_broker LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
option(BROKER_BUILD_DAEMON "Build the broker daemon (requires TWSAPI_ROOT)" ON)

find_package(Boost 1.81 REQUIRED COMPONENTS system)
find_package(nlohmann_json 3.10 REQUIRED)
find_package(spdlog REQUIRED)
find_package(Threads REQUIRED)

add_library(broker_ipc STATIC
    src/events.cpp
    src/ipc.cpp
    src/pacing.cpp
    src/risk.cpp)
target_include_directories(broker_ipc PUBLIC include)
target_link_libraries(broker_ipc PUBLIC
    Boost::system
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Threads::Threads)
target_compile_options(broker_ipc PRIVATE -Wall -Wextra -Wpedantic)

if(BROKER_BUILD_DAEMON)
    set(TWSAPI_ROOT "" CACHE PATH "Root of the unpacked IBKR TWS API (the directory containing source/)")
    if(NOT TWSAPI_ROOT)
        message(FATAL_ERROR "Set TWSAPI_ROOT to the unpacked IBKR API root (for example, /opt/IBJts)")
    endif()

    set(TWS_CLIENT_DIR "${TWSAPI_ROOT}/source/cppclient/client")
    set(TWS_SCHEMA_DIR "${TWSAPI_ROOT}/source/proto")
    if(NOT EXISTS "${TWS_CLIENT_DIR}/EClientSocket.h")
        message(FATAL_ERROR "Could not find the IBKR C++ client under ${TWS_CLIENT_DIR}")
    endif()
    if(NOT EXISTS "${TWS_CLIENT_DIR}/DefaultEWrapper.h")
        message(FATAL_ERROR "The selected IBKR API release must provide DefaultEWrapper.h")
    endif()

    find_package(Protobuf REQUIRED)
    find_library(BID_LIBRARY NAMES bidgcc000 bid PATHS "${TWS_CLIENT_DIR}/lib" REQUIRED)

    if(NOT IS_DIRECTORY "${TWS_SCHEMA_DIR}")
        message(FATAL_ERROR "Could not find IBKR protobuf schemas under ${TWS_SCHEMA_DIR}")
    endif()

    set(TWS_BUILD_CLIENT_DIR "${CMAKE_BINARY_DIR}/ibkr-api/client")
    set(TWS_BUILD_PROTO_DIR "${TWS_BUILD_CLIENT_DIR}/protobufUnix")
    file(COPY "${TWS_CLIENT_DIR}/" DESTINATION "${TWS_BUILD_CLIENT_DIR}")
    file(GLOB TWSAPI_SCHEMAS CONFIGURE_DEPENDS "${TWS_SCHEMA_DIR}/*.proto")
    if(NOT TWSAPI_SCHEMAS)
        message(FATAL_ERROR "No IBKR protobuf schemas were found under ${TWS_SCHEMA_DIR}")
    endif()
    file(MAKE_DIRECTORY "${TWS_BUILD_PROTO_DIR}")
    execute_process(
        COMMAND "${Protobuf_PROTOC_EXECUTABLE}"
            "--proto_path=${TWS_SCHEMA_DIR}"
            "--cpp_out=${TWS_BUILD_PROTO_DIR}"
            ${TWSAPI_SCHEMAS}
        RESULT_VARIABLE PROTOC_RESULT)
    if(NOT PROTOC_RESULT EQUAL 0)
        message(FATAL_ERROR "Could not regenerate IBKR protobuf C++ sources with the installed protoc")
    endif()

    file(GLOB TWSAPI_CPP CONFIGURE_DEPENDS "${TWS_BUILD_CLIENT_DIR}/*.cpp")
    file(GLOB TWSAPI_PROTO CONFIGURE_DEPENDS "${TWS_BUILD_PROTO_DIR}/*.cc")
    if(NOT TWSAPI_CPP)
        message(FATAL_ERROR "No IBKR C++ sources were found under ${TWS_BUILD_CLIENT_DIR}")
    endif()

    add_library(twsapi STATIC ${TWSAPI_CPP} ${TWSAPI_PROTO})
    target_include_directories(twsapi SYSTEM PUBLIC "${TWS_BUILD_CLIENT_DIR}" "${TWS_BUILD_PROTO_DIR}")
    target_compile_features(twsapi PUBLIC cxx_std_17)
    target_compile_options(twsapi PRIVATE -Wno-switch -Wno-unused-function)
    target_link_libraries(twsapi PUBLIC "${BID_LIBRARY}" protobuf::libprotobuf Threads::Threads)

    add_executable(broker
        src/main.cpp
        src/broker.cpp)
    target_link_libraries(broker PRIVATE
        broker_ipc
        twsapi)
    target_compile_options(broker PRIVATE -Wall -Wextra -Wpedantic)

    install(TARGETS broker RUNTIME DESTINATION bin)
endif()

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    include(GoogleTest)

    add_executable(broker_tests
        tests/test_config.cpp
        tests/test_events.cpp
        tests/test_ipc.cpp
        tests/test_pacing.cpp
        tests/test_risk.cpp
        tests/test_state.cpp)
    target_link_libraries(broker_tests PRIVATE
        broker_ipc
        GTest::gtest_main)
    target_compile_options(broker_tests PRIVATE -Wall -Wextra -Wpedantic)
    gtest_discover_tests(broker_tests)

    add_executable(broker_tws_tests
        src/broker.cpp
        tests/fake_tws/fake_gateway.cpp
        tests/test_broker.cpp)
    target_include_directories(broker_tws_tests PRIVATE tests/fake_tws)
    target_link_libraries(broker_tws_tests PRIVATE
        broker_ipc
        GTest::gtest_main)
    target_compile_options(broker_tws_tests PRIVATE -Wall -Wextra -Wpedantic)
    gtest_discover_tests(broker_tws_tests)
endif()
