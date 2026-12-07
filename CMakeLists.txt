cmake_minimum_required(VERSION 3.20)
set(CMAKE_POLICY_VERSION_MINIMUM "3.5")
project(L4Route VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(MINGW)
    add_link_options(-static -static-libgcc -static-libstdc++)
endif()

# Put all built executables directly into ${CMAKE_BINARY_DIR} (e.g. build/)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

include(FetchContent)

# 1. Standalone Asio (header-only async TCP/UDP/timers)
FetchContent_Declare(
    asio
    GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
    GIT_TAG asio-1-30-2
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(asio)

add_library(asio_iface INTERFACE)
target_include_directories(asio_iface INTERFACE ${asio_SOURCE_DIR}/asio/include)
target_compile_definitions(asio_iface INTERFACE ASIO_STANDALONE)

# 2. yaml-cpp
set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
set(YAML_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    yaml-cpp
    GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
    GIT_TAG 0.8.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(yaml-cpp)
if(TARGET yaml-cpp AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(yaml-cpp PRIVATE -include cstdint)
endif()

# 3. nlohmann/json
set(JSON_BuildTests OFF CACHE INTERNAL "")
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(nlohmann_json)

# 4. cpp-httplib (header-only HTTP/SSE server)
FetchContent_Declare(
    httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG v0.18.3
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(httplib)

add_library(httplib_iface INTERFACE)
target_include_directories(httplib_iface INTERFACE ${httplib_SOURCE_DIR})

# Common source files shared by gateway and unit tests
set(GATEWAY_CORE_SOURCES
    src/common/logger.cpp
    src/geoip/geoip.cpp
    src/metrics/metrics.cpp
    src/metrics/server.cpp
    src/router/sni.cpp
    src/health/registry.cpp
    src/health/checker.cpp
    src/loadbalancer/load_balancer.cpp
    src/config/config.cpp
    src/config/watcher.cpp
    src/proxy/rate_limiter.cpp
    src/proxy/auto_blocker.cpp
    src/proxy/dialer.cpp
    src/proxy/connection.cpp
    src/proxy/listener.cpp
    src/proxy/udp.cpp
    src/admin/server.cpp
)

add_library(gateway_core STATIC ${GATEWAY_CORE_SOURCES})
target_include_directories(gateway_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gateway_core PUBLIC
    asio_iface
    yaml-cpp::yaml-cpp
    nlohmann_json::nlohmann_json
    httplib_iface
)
target_compile_definitions(gateway_core PUBLIC
    L4ROUTE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)

if(WIN32)
    target_compile_definitions(gateway_core PUBLIC
        _WIN32_WINNT=0x0A00
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
    target_link_libraries(gateway_core PUBLIC ws2_32 mswsock)
endif()

# Main traffic-gateway executable
add_executable(traffic-gateway src/main.cpp)
target_link_libraries(traffic-gateway PRIVATE gateway_core)

# Dummy TCP/UDP backend executable
add_executable(dummy_backend src/bin/dummy_backend.cpp)
target_include_directories(dummy_backend PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(dummy_backend PRIVATE asio_iface)
if(WIN32)
    target_compile_definitions(dummy_backend PRIVATE _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(dummy_backend PRIVATE ws2_32 mswsock)
endif()

# Native C++ benchmark executable
add_executable(benchmark src/bin/benchmark.cpp)
target_include_directories(benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(benchmark PRIVATE asio_iface)
if(WIN32)
    target_compile_definitions(benchmark PRIVATE _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(benchmark PRIVATE ws2_32 mswsock)
endif()

# Unit test suite
add_executable(l4route_tests src/tests/unit_tests.cpp)
target_link_libraries(l4route_tests PRIVATE gateway_core)

enable_testing()
add_test(NAME l4route_unit_tests COMMAND l4route_tests)
