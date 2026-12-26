/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for random number failures in simulations.
//
// The simulation seed in State::ethCall() and State::estimateGas() comes from
// bytes::random(). Before the fix both random() overloads discarded the
// return value of ::RAND_bytes and narrowed std::size_t to int without a range
// check, so an entropy failure silently produced a partially written or
// uninitialized seed, and an oversized request could write past the int
// contract.
//
// A test-target-only hook lets each scenario request a bounded RAND_bytes
// failure. The hook is inert by default, so every other caller in the test
// executable keeps normal entropy behaviour. The initializer scenarios are
// socket-free; the State scenarios drive the live Blockchain/State machinery
// without opening any socket.

#include "libs/catch2/catch_amalgamated.hpp"
#include "SQLiteCpp/SQLiteCpp.h"

#include "bytes/hex.h"
#include "bytes/random.h"
#include "contract/encodedmessages.h"
#include "core/blockchain.h"
#include "core/state.h"
#include "net/http/jsonrpc/error.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/tx.h"
#include "utils/utils.h"
#include "../sdktestsuite.hpp"

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

// Only the calling test thread participates in the observation and failure scope.
thread_local int g_boundedRandFailures = 0;
thread_local std::size_t g_randRequests = 0;

struct BoundedRandFailure {
  BoundedRandFailure() { ++g_boundedRandFailures; }
  ~BoundedRandFailure() { --g_boundedRandFailures; }
  BoundedRandFailure(const BoundedRandFailure&) = delete;
  BoundedRandFailure& operator=(const BoundedRandFailure&) = delete;
};

void initializeSimulationContext(State& state) {
  const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
  state.initChain(0, 1'700'000'000ULL, {{validator, 10}});
}

}  // namespace

namespace bytes {
// Definition of the BUILD_TESTS-only hook declared in bytes/random.h.
extern "C" bool bdk_random_bytes_should_fail() {
  ++g_randRequests;
  return g_boundedRandFailures > 0;
}
}  // namespace bytes

TEST_CASE("Simulation RNG: sized initializer reports RAND_bytes failure",
          "[regression-simulation-rng-failure][rng-initializer-sized]") {
  std::array<std::uint8_t, 32> buffer{};
  const auto initializer = bytes::random(buffer.size());

  {
    BoundedRandFailure failure;
    // The initializer must surface the entropy failure instead of returning
    // success with an uninitialized destination.
    CHECK_THROWS_AS(initializer.to(buffer.data()), std::runtime_error);
  }

  // The failure was reported before any byte of the destination was written.
  for (const auto byte : buffer) CHECK(byte == 0);

  // Ordinary entropy still works once the bounded failure is withdrawn.
  CHECK_NOTHROW(initializer.to(buffer.data()));
}

TEST_CASE("Simulation RNG: span initializer reports RAND_bytes failure",
          "[regression-simulation-rng-failure][rng-initializer-unsized]") {
  std::array<std::uint8_t, 32> buffer{};
  const bytes::Span span(buffer.data(), buffer.size());

  {
    BoundedRandFailure failure;
    // The unsized initializer takes its size from the destination span and must
    // check the RAND_bytes result too.
    CHECK_THROWS_AS(bytes::random().to(span), std::runtime_error);
  }

  for (const auto byte : buffer) CHECK(byte == 0);
  CHECK_NOTHROW(bytes::random().to(span));
}

TEST_CASE("Simulation RNG: oversized request is rejected before writing",
          "[regression-simulation-rng-failure][rng-size-range]") {
  // One past INT_MAX cannot be represented by RAND_bytes' int parameter. The
  // request must be rejected before narrowing or touching the destination.
  const std::size_t oversized = static_cast<std::size_t>(INT_MAX) + 1u;
  std::uint8_t sentinel = 0x5A;

  CHECK_THROWS_AS(bytes::random(oversized).to(&sentinel), std::length_error);
  CHECK(sentinel == 0x5A);
}

TEST_CASE("Simulation RNG: eth_call seed failure is a bounded observable error",
          "[regression-simulation-rng-failure][rng-eth-call]") {
  const std::string path = SDKTestSuite::createTestDumpPath("rngFailureEthCall");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  initializeSimulationContext(state);

  // Any native contract reaches the simulation-seed construction in ethCall().
  const auto contracts = state.getCppContracts();
  REQUIRE_FALSE(contracts.empty());
  const Address target = contracts.front().second;

  const Address sender = bytes::hex("0x4200000000000000000000000000000000000011");
  state.setBalance(sender, uint256_t(1'000));
  Gas gas(1'000'000);
  const Bytes input;
  EncodedStaticCallMessage message(sender, target, gas, input);

  {
    BoundedRandFailure failure;
    const auto requestsBefore = g_randRequests;
    bool boundedError = false;
    try {
      state.ethCall(message);
      FAIL("eth_call returned normally although the simulation seed failed");
    } catch (const VMExecutionError& error) {
      boundedError = true;
      CHECK(error.code() == -32603);
      CHECK(std::string(error.message()).find("RAND_bytes") != std::string::npos);
    }
    CHECK(boundedError);
    CHECK(g_randRequests == requestsBefore + 1);
  }

  // The failed simulation is discarded: the caller's account is unchanged.
  CHECK(state.getNativeBalance(sender) == uint256_t(1'000));
  CHECK(state.getNativeNonce(sender) == 0);
}

TEST_CASE("Simulation RNG: estimateGas seed failure is a bounded observable error",
          "[regression-simulation-rng-failure][rng-estimate-gas]") {
  const std::string path = SDKTestSuite::createTestDumpPath("rngFailureEstimateGas");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  initializeSimulationContext(state);

  const Address sender = bytes::hex("0x4200000000000000000000000000000000000021");
  const Address absent = bytes::hex("0x4200000000000000000000000000000000000022");
  state.setBalance(sender, uint256_t(1'000));
  Gas gas(1'000'000);
  const Bytes input;
  EncodedCallMessage message(sender, absent, gas, uint256_t(5), input);

  {
    BoundedRandFailure failure;
    const auto requestsBefore = g_randRequests;
    bool boundedError = false;
    try {
      state.estimateGas(EncodedMessageVariant{message});
      FAIL("estimateGas returned normally although the simulation seed failed");
    } catch (const VMExecutionError& error) {
      boundedError = true;
      CHECK(error.code() == -32603);
      CHECK(std::string(error.message()).find("RAND_bytes") != std::string::npos);
    }
    CHECK(boundedError);
    CHECK(g_randRequests == requestsBefore + 1);
  }

  // The failed simulation is discarded: no balance moved to the destination.
  CHECK(state.getNativeBalance(sender) == uint256_t(1'000));
  CHECK(state.getNativeBalance(absent) == uint256_t(0));
  CHECK(state.getNativeNonce(sender) == 0);
}

TEST_CASE("Simulation RNG: fresh seed keeps simulation discard semantics",
          "[regression-simulation-rng-failure][rng-fresh-seed]") {
  const std::string path = SDKTestSuite::createTestDumpPath("rngFreshSeed");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  initializeSimulationContext(state);

  const Address sender = bytes::hex("0x4200000000000000000000000000000000000031");
  const Address absent = bytes::hex("0x4200000000000000000000000000000000000032");
  state.setBalance(sender, uint256_t(1'000));
  Gas gas(1'000'000);
  const Bytes input;
  EncodedCallMessage message(sender, absent, gas, uint256_t(5), input);

  // With no bounded failure the ordinary fresh seed is generated and the
  // discarded simulation neither funds nor creates the destination.
  const auto requestsBefore = g_randRequests;
  REQUIRE_NOTHROW(state.estimateGas(EncodedMessageVariant{message}));
  CHECK(g_randRequests == requestsBefore + 1);
  CHECK(state.getNativeBalance(sender) == uint256_t(1'000));
  CHECK(state.getNativeBalance(absent) == uint256_t(0));
  CHECK(state.getNativeNonce(sender) == 0);

  // Ordinary fresh seeds still initialize sized and unsized buffers.
  std::array<std::uint8_t, 32> sized{};
  CHECK_NOTHROW(bytes::random(sized.size()).to(sized.data()));
  std::array<std::uint8_t, 32> spanned{};
  CHECK_NOTHROW(bytes::random().to(bytes::Span(spanned.data(), spanned.size())));
}

TEST_CASE("Fresh and failed simulation seeds leave durable indexes unchanged",
          "[regression-simulation-rng-failure][rng-fresh-seed]") {
  const auto path = SDKTestSuite::createTestDumpPath("rngSeedIndexes");
  const auto options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  auto& state = blockchain.state();
  initializeSimulationContext(state);
  REQUIRE(blockchain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);

  const Address sender = bytes::hex("0x4200000000000000000000000000000000000041");
  const Address recipient = bytes::hex("0x4200000000000000000000000000000000000042");
  state.setBalance(sender, uint256_t(1'000));
  // Keep a real indexed event in the durable database. An empty index would
  // miss a simulation that overwrites or clears an existing log row.
  const Address emitter = bytes::hex("0x4200000000000000000000000000000000000043");
  const Event retained(0, Hash{}, 0, Hash{}, 0, emitter, Bytes{}, std::vector<Hash>{}, false);
  blockchain.storage().events().putEvent(retained);
  REQUIRE(blockchain.storage().events().getEvents({.fromBlock = 0, .toBlock = 0}, 10).size() == 1);
  const Hash retainedTx(uint256_t(0x42));
  blockchain.storage().putTxAdditionalData(
    TxAdditionalData{retainedTx, 21'000, true, sender});
  REQUIRE(blockchain.storage().getTxAdditionalData(retainedTx).has_value());
  const auto indexRows = [&] {
    const DB store(path + "/blocksDb/", DB::OpenMode::ReadOnly);
    std::vector<std::pair<Bytes, Bytes>> rows;
    for (const auto& row : store.getBatch(Bytes{})) rows.emplace_back(row.key, row.value);
    return rows;
  };
  const auto eventRows = [&] {
    SQLite::Database store(path + "/newEventsDb/events.db3", SQLite::OPEN_READONLY);
    SQLite::Statement query(store,
      "SELECT quote(address)||'|'||quote(event_index)||'|'||quote(block_number)||'|'||"
      "quote(block_hash)||'|'||quote(tx_index)||'|'||quote(tx_hash)||'|'||"
      "quote(data)||'|'||quote(topic_0)||'|'||quote(topic_1)||'|'||"
      "quote(topic_2)||'|'||quote(topic_3) FROM events ORDER BY rowid");
    std::vector<std::string> rows;
    while (query.executeStep()) rows.push_back(query.getColumn(0).getString());
    return rows;
  };
  const auto before = indexRows();
  REQUIRE_FALSE(before.empty());
  const auto beforeEvents = eventRows();
  REQUIRE_FALSE(beforeEvents.empty());
  for (bool estimate : {false, true}) {
    CAPTURE(estimate);
    const auto simulate = [&] {
      Gas gas(1'000'000);
      const Bytes input;
      EncodedCallMessage message(sender, recipient, gas, uint256_t(5), input);
      if (estimate) return state.estimateGas(EncodedMessageVariant{message}) > 0;
      return state.ethCall(EncodedMessageVariant{message}, std::nullopt).empty();
    };
    auto requests = g_randRequests;
    REQUIRE(simulate());
    CHECK(g_randRequests == requests + 1);
    CHECK(indexRows() == before);
    CHECK(eventRows() == beforeEvents);

    {
      BoundedRandFailure failure;
      requests = g_randRequests;
      REQUIRE_THROWS_AS(simulate(), VMExecutionError);
      CHECK(g_randRequests == requests + 1);
    }
    CHECK(indexRows() == before);
    CHECK(eventRows() == beforeEvents);
    CHECK(blockchain.storage().events().getEvents({.fromBlock = 0, .toBlock = 0}, 10).size() == 1);
    CHECK(state.getNativeBalance(sender) == uint256_t(1'000));
    CHECK(state.getNativeBalance(recipient) == 0);
    CHECK(state.getNativeNonce(sender) == 0);
  }
}
