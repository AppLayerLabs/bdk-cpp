set(TESTS_HEADERS "")
set(TESTS_SOURCES "")

if(BUILD_TESTS)
  # Instrumented ABI/host test translation units can each use several GiB.
  # Share one bounded compile pool with the parent targets so a high --parallel
  # setting remains within the same memory budget, including cold builds.
  if(CMAKE_GENERATOR MATCHES "^Ninja" AND CMAKE_CXX_FLAGS MATCHES "-fsanitize")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS bdk_sanitizer_compile=2)
    set(CMAKE_JOB_POOL_COMPILE bdk_sanitizer_compile)
    set(CMAKE_JOB_POOL_COMPILE bdk_sanitizer_compile PARENT_SCOPE)
    message(STATUS "Sanitizer compile pool: 2 jobs")
  endif()

  list(APPEND TESTS_HEADERS
    ${CMAKE_SOURCE_DIR}/tests/sdktestsuite.hpp
  )
  list(APPEND TESTS_SOURCES
    ${CMAKE_SOURCE_DIR}/tests/sdktestsuite.cpp
    ${CMAKE_SOURCE_DIR}/tests/contract/precompiles.cpp
  )

  # Pick up every regression test file by itself, so a new test does not
  # need a change in this file. The naming and tag convention is described
  # in tests/regression/README.md; the glob is restricted to *.cpp so stray
  # files cannot be picked up, and CONFIGURE_DEPENDS re-globs on re-configure.
  file(GLOB REGRESSION_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/regression/*.cpp)
  list(SORT REGRESSION_TESTS)
  list(APPEND TESTS_SOURCES ${REGRESSION_TESTS})

  list(APPEND TESTS_SOURCES
    ${CMAKE_SOURCE_DIR}/tests/unit/contract/abi.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/contract/modexp.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/contract/contractabigenerator.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/contract/erc20.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/contract/event.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/contract/evmcontractexecutor.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/contract/executioncontext.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/net/httperror.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/net/jsonrpcparser.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/core/storage.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/clargs.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/db.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/dynamicexception.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/ecdsa.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/evmcconv.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/hex.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/intconv.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/jsonabi.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/merkle.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/options.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/randomgen.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/safehash.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/strconv.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/strings.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/tx.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/uintconv.cpp
    ${CMAKE_SOURCE_DIR}/tests/unit/utils/utils.cpp
  )

  list(APPEND TESTS_SOURCES
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/calltracer.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/createcontract.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/dexv2.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/erc20.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/erc20wrapper.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/erc721test.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/evm.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/nativewrapper.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/pebble.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/precompiles.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/randomness.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/simplecontract.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/snailtracer.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/staticcapabilityprobe.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/throwtest.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/orderbook.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/contract/evmcalls.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/core/blockchain.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/core/comet.cpp
    ${CMAKE_SOURCE_DIR}/tests/integration/net/httpjsonrpc.cpp
  )

  # Conditionally add variables tests based on the respective CMake flag.
  # This is done because SafeUint/SafeInt tests are extremely slow to compile due to heavy usage of templates.
  if(BUILD_SAFEVAR_TESTS)
    list(APPEND TESTS_SOURCES
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/reentrancyguard.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safeaddress.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safearray.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safebool.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safebytes.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safeint.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safemultiset.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safestring.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safetuple.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safeuint.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safeunorderedmap.cpp
      ${CMAKE_SOURCE_DIR}/tests/unit/safevars/safevector.cpp
    )
  endif()

  # Conditionally add benchmark tests based on the respective CMake flag.
  if(BUILD_BENCHMARK_TESTS)
    list(APPEND TESTS_SOURCES
      ${CMAKE_SOURCE_DIR}/tests/benchmark/erc20.cpp
      ${CMAKE_SOURCE_DIR}/tests/benchmark/erc721.cpp
      ${CMAKE_SOURCE_DIR}/tests/benchmark/snailtracer.cpp
      ${CMAKE_SOURCE_DIR}/tests/benchmark/snailtraceroptimized.cpp
      ${CMAKE_SOURCE_DIR}/tests/benchmark/uniswapv2.cpp
    )
  endif()

  # The Catch2 execution sandbox runs the test binary outside the source
  # checkout, so a test cannot open the checked-out OrderBook sources at run
  # time. Bake the exact checked-out bytes into a generated translation unit
  # at configure time instead: the source-text regressions then still describe
  # the tree that was built, while never depending on a run-time source path.
  set(BDK_ORDERBOOK_SNAPSHOT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${BDK_ORDERBOOK_SNAPSHOT_DIR}")
  set(BDK_ORDERBOOK_HEADER_PATH
    "${CMAKE_SOURCE_DIR}/src/contract/templates/orderbook/orderbook.h")
  set(BDK_ORDERBOOK_SOURCE_PATH
    "${CMAKE_SOURCE_DIR}/src/contract/templates/orderbook/orderbook.cpp")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${BDK_ORDERBOOK_HEADER_PATH}" "${BDK_ORDERBOOK_SOURCE_PATH}")
  file(READ "${BDK_ORDERBOOK_HEADER_PATH}" BDK_ORDERBOOK_HEADER_TEXT)
  file(READ "${BDK_ORDERBOOK_SOURCE_PATH}" BDK_ORDERBOOK_SOURCE_TEXT)
  file(WRITE "${BDK_ORDERBOOK_SNAPSHOT_DIR}/bdk_orderbook_source_snapshot.cpp"
"// Generated at configure time from the checked-out OrderBook sources.
// tests/integration/contract/orderbook.cpp consumes these snapshots so the
// source-text regressions never depend on a run-time source path.
namespace bdk_test_snapshot {
const char* orderBookHeaderText() {
  return R\"BDKSRC(
${BDK_ORDERBOOK_HEADER_TEXT}
)BDKSRC\";
}
const char* orderBookSourceText() {
  return R\"BDKSRC(
${BDK_ORDERBOOK_SOURCE_TEXT}
)BDKSRC\";
}
}  // namespace bdk_test_snapshot
")
  list(APPEND TESTS_SOURCES
    "${BDK_ORDERBOOK_SNAPSHOT_DIR}/bdk_orderbook_source_snapshot.cpp")

  # Test-target-only compilation of State with the native fixture seam enabled.
  # The root CMakeLists.txt adds this object file directly to bdkd-tests ahead
  # of bdk_lib, so the production archive member compiled without BUILD_TESTS is
  # not used by the test executable. The production daemon never links this
  # object and therefore never acquires the fixture registry.
  add_library(bdk_test_native_state OBJECT
    ${CMAKE_SOURCE_DIR}/src/core/state.cpp
  )
  target_compile_definitions(bdk_test_native_state PRIVATE BUILD_TESTS)
  target_include_directories(bdk_test_native_state PRIVATE
    ${OPENSSL_INCLUDE_DIR} ${ETHASH_INCLUDE_DIR} ${KECCAK_INCLUDE_DIR}
    ${EVMC_INCLUDE_DIR} ${EVMONE_INCLUDE_DIR} ${ROCKSDB_INCLUDE_DIR}
    ${SECP256K1_INCLUDE_DIR}
  )
  add_dependencies(bdk_test_native_state gen-proto)
  target_link_libraries(bdk_test_native_state PRIVATE gen-proto)
endif()

set(TESTS_HEADERS ${TESTS_HEADERS} PARENT_SCOPE)
set(TESTS_SOURCES ${TESTS_SOURCES} PARENT_SCOPE)

