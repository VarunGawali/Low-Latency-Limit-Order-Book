cmake_minimum_required(VERSION 3.20)
project(lowlatency_lob VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LOB_BUILD_TESTS "Build unit tests (fetches GoogleTest)" ON)
option(LOB_BUILD_BENCH "Build latency benchmarks" ON)
option(LOB_NATIVE_ARCH "Optimize for the build machine's CPU" ON)

# ---- warnings / optimization ----
add_library(lob_options INTERFACE)
if(MSVC)
  target_compile_options(lob_options INTERFACE /W4 /permissive- $<$<CONFIG:Release>:/O2 /Oi /GL>)
  target_link_options(lob_options INTERFACE $<$<CONFIG:Release>:/LTCG>)
else()
  target_compile_options(lob_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow
                         $<$<CONFIG:Release>:-O3>)
  if(LOB_NATIVE_ARCH)
    target_compile_options(lob_options INTERFACE $<$<CONFIG:Release>:-march=native>)
  endif()
endif()

# ---- core library ----
add_library(lob src/order_book.cpp src/huge_alloc.cpp)
target_include_directories(lob PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(lob PUBLIC lob_options)
if(WIN32)
  target_link_libraries(lob PUBLIC advapi32)  # token privileges for large pages
endif()

find_package(Threads REQUIRED)

# ---- networking: TCP order-entry gateway ----
add_library(lob_net src/gateway.cpp)
target_link_libraries(lob_net PUBLIC lob Threads::Threads)
if(WIN32)
  target_compile_definitions(lob_net PUBLIC _WIN32_WINNT=0x0A00)  # WSAPoll needs Vista+
  target_link_libraries(lob_net PUBLIC ws2_32)
endif()

add_executable(lob_demo src/main.cpp)
target_link_libraries(lob_demo PRIVATE lob)

add_executable(lob_server src/server_main.cpp)
target_link_libraries(lob_server PRIVATE lob_net)

# ---- tests ----
if(LOB_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(lob_tests tests/test_order_book.cpp tests/test_memory.cpp tests/test_price_ladder.cpp
                           tests/test_spsc_ring.cpp tests/test_pipeline.cpp tests/test_gateway.cpp
                           tests/test_market_data.cpp)
  target_link_libraries(lob_tests PRIVATE lob lob_net GTest::gtest_main Threads::Threads)
  include(GoogleTest)
  gtest_discover_tests(lob_tests)
endif()

# ---- benchmarks ----
if(LOB_BUILD_BENCH)
  add_executable(lob_bench bench/bench_order_book.cpp)
  target_link_libraries(lob_bench PRIVATE lob)

  add_executable(lob_bench_spsc bench/bench_spsc.cpp)
  target_link_libraries(lob_bench_spsc PRIVATE lob Threads::Threads)

  add_executable(lob_bench_pipeline bench/bench_pipeline.cpp)
  target_link_libraries(lob_bench_pipeline PRIVATE lob Threads::Threads)

  add_executable(lob_bench_gateway bench/bench_gateway.cpp)
  target_link_libraries(lob_bench_gateway PRIVATE lob_net)
endif()
