# ===========================================================================
# PRE-SETUP
# ===========================================================================

cmake_minimum_required(VERSION 3.19.0)

include(cmake/cable/bootstrap.cmake)
include(CableBuildInfo)
include(CableBuildType)
include(GNUInstallDirs)

cable_set_build_type(DEFAULT Debug CONFIGURATION_TYPES Debug;Release;RelWithDebInfo)

# Map current configuration to configurations of imported targets.
set(CMAKE_MAP_IMPORTED_CONFIG_Debug Debug)
set(CMAKE_MAP_IMPORTED_CONFIG_RelWithDebInfo Debug)

# Avoid warning about DOWNLOAD_EXTRACT_TIMESTAMP in CMake 3.24+
if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
  cmake_policy(SET CMP0135 NEW)
endif()

# Avoid FindBoost deprecation message in CMake 3.30+
if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.30.0")
  cmake_policy(SET CMP0167 NEW)
endif()

# ===========================================================================
# SETUP
# ===========================================================================

# Project data and params
# CMake 3.19 rejects the C++23 cache value even in its compiler ABI probe.
if(CMAKE_VERSION VERSION_LESS "3.20")
  unset(CMAKE_CXX_STANDARD)
  unset(CMAKE_CXX_STANDARD CACHE)
endif()
project(bdk VERSION 0.2.0 DESCRIPTION "AppLayer Blockchain Development Kit")

set(DEBUG ON CACHE BOOL "Debug mode")
set(USE_LINT OFF CACHE BOOL "Run linter on compile (clang-tidy)")

set(BUILD_TESTS ON CACHE BOOL "Build unit tests")
set(BUILD_SAFEVAR_TESTS ON CACHE BOOL "Build tests for SafeVars (contract variables) - requires BUILD_TESTS")
set(BUILD_BENCHMARK_TESTS OFF CACHE BOOL "Build tests for benchmarks - requires BUILD_TESTS")
set(BUILD_DISCOVERY ON CACHE BOOL "Build helper discovery node program")
set(BUILD_TOOLS OFF CACHE BOOL "Build tools related to subnet")
set(BUILD_TESTNET OFF CACHE BOOL "Build the project for testnet")
set(BDK_NATIVE_REGISTRY "legacy" CACHE STRING "Native creation registry: legacy, workload-v1, testnet-v1, release-v1")
set_property(CACHE BDK_NATIVE_REGISTRY PROPERTY STRINGS legacy workload-v1 testnet-v1 release-v1)

if(BDK_NATIVE_REGISTRY STREQUAL "legacy")
  if(BUILD_TESTNET)
    set(bdk_native_registry testnet-v1)
  else()
    set(bdk_native_registry workload-v1)
  endif()
elseif(BDK_NATIVE_REGISTRY STREQUAL "testnet-v1")
  if(NOT BUILD_TESTNET)
    message(FATAL_ERROR "BDK_NATIVE_REGISTRY=testnet-v1 requires BUILD_TESTNET=ON")
  endif()
  set(bdk_native_registry testnet-v1)
elseif(BDK_NATIVE_REGISTRY STREQUAL "workload-v1" OR BDK_NATIVE_REGISTRY STREQUAL "release-v1")
  if(BUILD_TESTNET)
    message(FATAL_ERROR "BDK_NATIVE_REGISTRY=${BDK_NATIVE_REGISTRY} requires BUILD_TESTNET=OFF")
  endif()
  set(bdk_native_registry "${BDK_NATIVE_REGISTRY}")
else()
  message(FATAL_ERROR "Unknown BDK_NATIVE_REGISTRY: ${BDK_NATIVE_REGISTRY}")
endif()

if(bdk_native_registry STREQUAL "release-v1")
  add_compile_definitions(BDK_NATIVE_RELEASE_V1)
endif()
message(STATUS "Native creation registry: ${bdk_native_registry}")

# CMake compiler params and flags
# TODO: -Wno-c++26-extensions is included because zpp_libs uses name-independent declarations (vars named "_").
# This should be resolved at a later date, but was turned off for now because it doesn't affect us
if(CMAKE_VERSION VERSION_LESS "3.20")
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:-std=c++23>")
else()
  set(CMAKE_CXX_STANDARD 23)
  set(CMAKE_CXX_STANDARD_REQUIRED TRUE)
  set(CMAKE_CXX_EXTENSIONS OFF)
endif()
if(DEBUG)
  # Extra -f params provide faster compile time
  add_compile_options(
    "$<$<COMPILE_LANGUAGE:CXX>:-O0>"
    "$<$<COMPILE_LANGUAGE:CXX>:-g>"
    "$<$<COMPILE_LANGUAGE:CXX>:-Wno-c++26-extensions>"
    "$<$<COMPILE_LANGUAGE:CXX>:-fsanitize=address>"
    "$<$<COMPILE_LANGUAGE:CXX>:-fno-inline>"
    "$<$<COMPILE_LANGUAGE:CXX>:-fno-eliminate-unused-debug-types>"
    "$<$<COMPILE_LANGUAGE:CXX>:-fstack-protector>"
  )
  add_link_options("$<$<LINK_LANGUAGE:CXX>:-fsanitize=address>")
elseif(SONARQUBE_ANALYSIS)
  add_compile_options(
    "$<$<COMPILE_LANGUAGE:CXX>:-O0>"
    "$<$<COMPILE_LANGUAGE:CXX>:-g>"
    "$<$<COMPILE_LANGUAGE:CXX>:-Wno-c++26-extensions>"
    "$<$<COMPILE_LANGUAGE:CXX>:--coverage>"
  )
  add_link_options("$<$<LINK_LANGUAGE:CXX>:--coverage>")
else()
  add_compile_options(
    "$<$<COMPILE_LANGUAGE:CXX>:-O2>"
    "$<$<COMPILE_LANGUAGE:CXX>:-Wno-c++26-extensions>"
    "$<$<COMPILE_LANGUAGE:CXX>:-Werror=unused-variable>"
  )
endif()
if(USE_LINT)
  set(CMAKE_CXX_CLANG_TIDY "clang-tidy;-header-filter=.;-checks=-*,abseil-*,boost-*,bugprone-*,cert-*,clang-analyzer-*,concurrency-*,cppcoreguidelines-*,hicpp-*,misc-*,modernize-*,performance-*,portability-*,readability-*")
endif()

# CMake general params
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_FIND_LIBRARY_SUFFIXES ".a") # Always look for static libraries - "ZLIB_USE_STATIC_LIBS" was added in CMake 3.24
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # For clang-tidy

# CMake paths for the deps subfolder (prioritize dependencies coming from it)
set(CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/deps/target")
set(CMAKE_INCLUDE_PATH "${CMAKE_SOURCE_DIR}/deps/target/include")
set(CMAKE_LIBRARY_PATH "${CMAKE_SOURCE_DIR}/deps/target/lib;${CMAKE_SOURCE_DIR}/deps/target/lib64")

# Optionally use mold as the linker if it is installed
find_program(MOLD "mold")
if(MOLD)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fuse-ld=mold")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fuse-ld=mold")
  message(STATUS "Using mold as linker")
endif()

# Set preprocessor macros based on CMake flags
if(BUILD_TESTNET)
  add_definitions(-DBUILD_TESTNET)
endif()
# BUILD_TESTS is deliberately not defined globally: the production library and
# daemon must be compiled without the test-only native fixture seam. The test
# executable receives the definition below, and src/core/state.cpp is compiled a
# second time (with BUILD_TESTS) into a test-only object library.
if(BUILD_BENCHMARK_TESTS)
  add_compile_definitions(BUILD_BENCHMARK_TESTS)
endif()

# Print the resulting config values
if(CMAKE_VERSION VERSION_LESS "3.20")
  message(STATUS "C++ standard: 23 (explicit compiler option for CMake 3.19)")
else()
  message(STATUS "C++ standard: ${CMAKE_CXX_STANDARD}")
  message(STATUS "C++ standard is required: ${CMAKE_CXX_STANDARD_REQUIRED}")
  message(STATUS "C++ extensions: ${CMAKE_CXX_EXTENSIONS}")
endif()
message(STATUS "C++ flags: ${CMAKE_CXX_FLAGS}")
message(STATUS "C++ clang-tidy flags: ${CMAKE_CXX_CLANG_TIDY}")

message(STATUS "Using PIC: ${CMAKE_POSITION_INDEPENDENT_CODE}")
message(STATUS "Find libs with suffix: ${CMAKE_FIND_LIBRARY_SUFFIXES}")
message(STATUS "Export compile commands (for clang-tidy): ${CMAKE_EXPORT_COMPILE_COMMANDS}")

message(STATUS "Deps subfolder prefix path: ${CMAKE_PREFIX_PATH}")
message(STATUS "Deps subfolder include path: ${CMAKE_INCLUDE_PATH}")
message(STATUS "Deps subfolder library path: ${CMAKE_LIBRARY_PATH}")

message("Building tests: ${BUILD_TESTS}")
message("Building SafeVar tests: ${BUILD_SAFEVAR_TESTS}")
message("Building benchmark tests: ${BUILD_BENCHMARK_TESTS}")
message("Building Discovery Node: ${BUILD_DISCOVERY}")
message("Building tools: ${BUILD_TOOLS}")
message("Building testnet: ${BUILD_TESTNET}")
message("Using lint: ${USE_LINT}")

# ===========================================================================
# CONFIG
# ===========================================================================

# Set project version inside the code (forcefully so changes in the .in file are always reflected correctly to the compiler)
configure_file(
  ${CMAKE_SOURCE_DIR}/src/utils/options.h.in
  ${CMAKE_SOURCE_DIR}/src/utils/options.h
  @ONLY
)

cable_add_buildinfo_library(PROJECT_NAME bdk)

# System package configs (built-in)
set(Boost_USE_STATIC_LIBS ON)
set(OPENSSL_USE_STATIC_LIBS ON)
set(Protobuf_USE_STATIC_LIBS ON)

# Find the project's dependencies
find_package(Threads)
find_package(Boost 1.83.0 REQUIRED COMPONENTS chrono container filesystem nowide program_options thread)
find_package(CometBFT REQUIRED)
find_package(CryptoPP 8.2.0 REQUIRED)
find_package(OpenSSL 1.1.1 REQUIRED)
find_package(RocksDB REQUIRED)
find_package(SQLiteCpp REQUIRED)
find_package(ethash REQUIRED)
# evmone 0.24 vendors the EVMC headers and no longer installs an EVMC package.
set(EVMC_INCLUDE_DIR "${CMAKE_PREFIX_PATH}/include")
if(NOT EXISTS "${EVMC_INCLUDE_DIR}/evmc/evmc.h")
  message(FATAL_ERROR "Install the pinned evmone dependency with vendored EVMC headers")
endif()
find_package(libsecp256k1 REQUIRED)
find_package(protobuf REQUIRED PATHS "${CMAKE_PREFIX_PATH}" NO_DEFAULT_PATH)

# Add catch2 as a library
add_library(catch2
  ${CMAKE_SOURCE_DIR}/src/libs/catch2/catch_amalgamated.hpp
  ${CMAKE_SOURCE_DIR}/src/libs/catch2/catch_amalgamated.cpp
)
target_include_directories(catch2 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/catch2)
target_compile_definitions(catch2 PRIVATE CATCH_AMALGAMATED_CUSTOM_MAIN)

# Check compiler variable sizes
include(cmake/CheckSizes.cmake)

# Generate the code of all the CometBFT proto files (with the has_vote hack)
# using the old protoc logic which did work, will generate target gen-proto
include(cmake/GenerateCometBFTProto_NoExp.cmake)

# Include directories for headers and libs
include_directories(
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/src"
  "${CMAKE_SOURCE_DIR}/src/libs"
  "${CMAKE_SOURCE_DIR}/build"
  "${CMAKE_SOURCE_DIR}/build/deps/include"
  "${CMAKE_SOURCE_DIR}/deps/include"
)

link_directories(
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/src"
  "${CMAKE_SOURCE_DIR}/src/libs"
  "${CMAKE_SOURCE_DIR}/build"
  "${CMAKE_SOURCE_DIR}/build/deps/lib"
  "${CMAKE_SOURCE_DIR}/deps/lib"
)

# ===========================================================================
# BUILD
# ===========================================================================

# Organize, compile and link bdk libs
add_subdirectory(src/contract)
add_subdirectory(src/core)
add_subdirectory(src/net)
add_subdirectory(src/utils)
add_subdirectory(tests)

# GCC 16 can combine adjacent Pebble destructor stores into an aligned SIMD
# store even though the destination is only 8-byte aligned. Disable only that
# optimization, only for this translation unit, on affected compiler versions.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16)
  set_property(
    SOURCE "${CMAKE_SOURCE_DIR}/src/contract/templates/pebble.cpp"
    APPEND PROPERTY COMPILE_OPTIONS -fno-tree-slp-vectorize
  )
endif()

add_library(bdk_lib STATIC
  ${UTILS_HEADERS} ${UTILS_SOURCES} ${CONTRACT_HEADERS} ${CONTRACT_SOURCES}
  ${CORE_HEADERS} ${CORE_SOURCES} ${NET_HEADERS} ${NET_SOURCES}
)

target_include_directories(bdk_lib PRIVATE
  ${OPENSSL_INCLUDE_DIR} ${ETHASH_INCLUDE_DIR} ${KECCAK_INCLUDE_DIR}
  ${EVMONE_INCLUDE_DIR} ${ROCKSDB_INCLUDE_DIR} ${SECP256K1_INCLUDE_DIR}
)
target_include_directories(bdk_lib PUBLIC "${EVMC_INCLUDE_DIR}")

# gen-proto contains all the generated .proto headers and sources
target_link_libraries(bdk_lib
  PRIVATE
    Boost::headers Boost::chrono Boost::container Boost::filesystem Boost::nowide Boost::program_options Boost::thread
    ${CRYPTOPP_LIBRARIES}
    libsecp256k1::secp256k1
    ethash::ethash ethash::keccak
    RocksDB::rocksdb
    OpenSSL::SSL OpenSSL::Crypto
    protobuf::libprotobuf
    -l:liblz4.a
    SQLiteCpp
  PUBLIC
    gen-proto
    "${CMAKE_SOURCE_DIR}/deps/target/lib/libevmone.a"
    "${CMAKE_SOURCE_DIR}/deps/target/lib/libblst.a"
)

add_subdirectory(src/bins)

if(BUILD_TESTS AND BUILD_FAUCET AND BUILD_NETWORK_SIM)
  file(GLOB utility_test_cases CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/net/utility/*_case.cpp")
  add_executable(utility-tests tests/integration/net/utility/utility_main.cpp ${utility_test_cases})
  target_link_libraries(utility-tests PRIVATE rollup_faucet_lib network_sim_lib bdk_lib catch2)
endif()

# ---------------------------------------------------------------------------
# Test-only native fixture wiring.
#
# bdk_lib and every production binary (including bdkd) are compiled without
# BUILD_TESTS. Only the test executable receives the fixture seam: its State
# translation unit is recompiled into bdk_test_native_state with BUILD_TESTS and
# that object file is placed directly on the bdkd-tests link line, ahead of
# bdk_lib. The test therefore uses the seam-enabled State definitions and the
# seam-free archive member is never pulled in. This is build-target isolation,
# not a global definition.
# Comet's read-only queue observations and controlled queue fixture use the
# same link isolation: compile its source directly for the test executable.
# ---------------------------------------------------------------------------
if(BUILD_TESTS AND TARGET bdkd-tests)
  target_compile_definitions(bdkd-tests PRIVATE BUILD_TESTS)
  target_sources(bdkd-tests PRIVATE $<TARGET_OBJECTS:bdk_test_native_state>)
  target_sources(bdkd-tests PRIVATE ${CMAKE_SOURCE_DIR}/src/core/comet.cpp)
  add_dependencies(bdkd-tests bdk_test_native_state bdkd networkdeployer)
endif()

