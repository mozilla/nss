# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

# Benchmarks for NSS, built with CodSpeed's Google Benchmark fork and linked
# against an NSS build produced by build.sh. See bench/README.md.

cmake_minimum_required(VERSION 3.16)
include(FetchContent)

project(nss_bench LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(NSS_DIST "${CMAKE_CURRENT_SOURCE_DIR}/../../dist" CACHE PATH
    "The --dist directory of an NSS build")
set(NSS_BUILD_TYPE "Release" CACHE STRING
    "Build type of the NSS build to link against (Release or Debug)")

get_filename_component(NSS_DIST "${NSS_DIST}" ABSOLUTE)
set(NSS_OBJDIR "${NSS_DIST}/${NSS_BUILD_TYPE}")
if(NOT EXISTS "${NSS_OBJDIR}/lib/libnss3.so")
  message(FATAL_ERROR "No NSS build in ${NSS_OBJDIR}. Build NSS with "
                      "./build.sh -o --dist=<dir> and pass -DNSS_DIST=<dir>.")
endif()

set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_DOWNLOAD_DEPENDENCIES ON CACHE BOOL "" FORCE)
FetchContent_Declare(
  google_benchmark
  GIT_REPOSITORY https://github.com/CodSpeedHQ/codspeed-cpp
  GIT_TAG v3.0.1
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR google_benchmark)
FetchContent_MakeAvailable(google_benchmark)

set(NSS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_library(nss_bench_deps INTERFACE)
target_include_directories(nss_bench_deps INTERFACE
  "${NSS_DIST}/public/nss"
  "${NSS_DIST}/private/nss"
  "${NSS_OBJDIR}/include/nspr"
  "${NSS_ROOT}/cpputil")
target_link_directories(nss_bench_deps INTERFACE "${NSS_OBJDIR}/lib")
target_link_libraries(nss_bench_deps INTERFACE
  benchmark::benchmark ssl3 smime3 nss3 nssutil3 plds4 plc4 nspr4)

add_executable(crypto_bench crypto_bench.cc)
target_link_libraries(crypto_bench PRIVATE nss_bench_deps)

add_executable(ssl_bench
  ssl_bench.cc
  "${NSS_ROOT}/cpputil/dummy_io.cc"
  "${NSS_ROOT}/cpputil/dummy_io_fwd.cc")
target_link_libraries(ssl_bench PRIVATE nss_bench_deps)

# DT_RPATH rather than DT_RUNPATH, so that the dependencies of libnss3 (and
# softoken and freebl, which it loads at runtime) are found in the same place.
set_target_properties(crypto_bench ssl_bench PROPERTIES
  BUILD_RPATH "${NSS_OBJDIR}/lib")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(nss_bench_deps INTERFACE "LINKER:--disable-new-dtags")
endif()
