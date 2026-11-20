/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the validator index in snapshots.
//
// State::saveSnapshot() serializes every validator set that State keeps track
// of, one 41-byte record per validator (33-byte compressed secp256k1 public key
// followed by the big-endian int64 voting power). The old code indexes
// the inner validator loop with the *outer* set index (`validators[i]`), so a
// set whose cardinality differs from its index in validatorSets_ is written
// with the wrong records (and, once a set has fewer validators than its outer
// index, out of bounds).
//
// This oracle hand-builds snapshot databases from independent literal key
// material and drives the real product paths only: State::loadSnapshot() and
// State::saveSnapshot(), plus State::getValidatorSet(),
// State::validatorCometAddressToEthAddress(), State::ethCall() for EVMC coinbase,
// and, for the uninterrupted-execution comparison, State::initChain() and
// State::processBlock(). Every expected byte string is derived from the test
// fixture inputs (public keys and powers), never from the product serializer,
// so a defective serializer cannot make the oracle agree with the defect.
//
// The fixture schedule is deliberately irregular:
//   activation height 0 -> 4 validators
//   activation height 2 -> 3 validators
//   activation height 4 -> 0 validators (zero cardinality)
//   activation height 6 -> 1 validator  (outer index 1, one validator)
//   activation height 8 -> 2 validators
// With snapshot metadata height 6 the staged deque is
// [8:2, 6:1, 4:0, 2:3, 0:4] and the current set is the outer-index-1
// one-validator set. On the baseline the outer index 0 set is written with the
// wrong records (deterministic equality failure) and the outer index 1/3/4 sets
// read out of bounds (sanitizer fault / undefined release behaviour).
//
// The file uses no network: no sockets, HTTP,
// P2P or CometBFT facilities are used.

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"
#include "contract/encodedmessages.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "libs/base64.hpp"
#include "utils/db.h"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/intconv.h"
#include "utils/strconv.h"
#include "utils/uintconv.h"
#include "utils/utils.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
  constexpr size_t rvsiRecordSize = 41;

  // Independent key material: each public key is re-derived from the test
  // suite's own secp256k1 fixture keys, never from the product's serializer.
  Bytes rvsiPubKey(size_t index) {
    const Bytes keyBytes = base64::decode_into<Bytes>(cometTestKeys[index].priv_key);
    return Secp256k1::toPub(PrivKey(keyBytes)).asBytes();
  }

  // Test-local reference encoding: 33-byte compressed key then 8-byte int64
  // power, per validator, in the given order.
  Bytes rvsiSerialize(const std::vector<CometValidatorUpdate>& validators) {
    Bytes serialized;
    for (const CometValidatorUpdate& validator : validators) {
      Utils::appendBytes(serialized, validator.publicKey);
      Utils::appendBytes(serialized, IntConv::int64ToBytes(validator.power));
    }
    return serialized;
  }

  std::vector<CometValidatorUpdate> rvsiSet(std::initializer_list<size_t> indices) {
    std::vector<CometValidatorUpdate> set;
    for (size_t index : indices) {
      set.push_back(CometValidatorUpdate{rvsiPubKey(index), static_cast<int64_t>(10 + index)});
    }
    return set;
  }

  // Activation height -> validator set (distinct identities, unequal and zero
  // cardinalities).
  std::map<uint64_t, std::vector<CometValidatorUpdate>> rvsiSchedule() {
    std::map<uint64_t, std::vector<CometValidatorUpdate>> schedule;
    schedule.emplace(0, rvsiSet({0, 1, 2, 3}));
    schedule.emplace(2, rvsiSet({4, 5, 6}));
    schedule.emplace(4, std::vector<CometValidatorUpdate>());
    schedule.emplace(6, rvsiSet({7}));
    schedule.emplace(8, rvsiSet({8, 9}));
    return schedule;
  }

  // Hand-builds a snapshot database: the metadata pair plus one validatorSets
  // row per activation height, keyed by the activation height.
  void rvsiWriteSnapshot(
    const std::string& path, uint64_t height, uint64_t timeMicros,
    const std::map<uint64_t, std::vector<CometValidatorUpdate>>& schedule
  ) {
    DB db(path);
    DBBatch metadata;
    metadata.push_back(
      StrConv::stringToBytes("height_"), UintConv::uint64ToBytes(height),
      DBPrefix::snapshotMetadata
    );
    metadata.push_back(
      StrConv::stringToBytes("timeMicros_"), UintConv::uint64ToBytes(timeMicros),
      DBPrefix::snapshotMetadata
    );
    metadata.push_back(
      StrConv::stringToBytes("__END__"), Bytes(), DBPrefix::snapshotMetadata
    );
    db.putBatch(metadata);

    DBBatch rows;
    for (const auto& [setHeight, validators] : schedule) {
      rows.push_back(
        UintConv::uint64ToBytes(setHeight), rvsiSerialize(validators),
        DBPrefix::validatorSets
      );
    }
    db.putBatch(rows);
  }

  // Reads the persisted validator-set schedule: activation height -> raw row.
  std::map<uint64_t, Bytes> rvsiReadSchedule(const std::string& path) {
    DB db(path);
    std::map<uint64_t, Bytes> rows;
    for (const DBEntry& entry : db.getBatch(DBPrefix::validatorSets)) {
      rows[UintConv::bytesToUint64(entry.key)] = entry.value;
    }
    return rows;
  }

  Bytes rvsiCoinbaseWord(State& state, uint64_t height) {
    // Simulated initcode returns COINBASE as a full EVM word.
    const Bytes initcode{0x41, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
    const Address sender{};
    Gas gas(200'000);
    const EncodedCreateMessage create(sender, gas, uint256_t(0), initcode);
    return state.ethCall(EncodedMessageVariant{create}, height);
  }

  void rvsiRequireSameSet(
    const std::vector<CometValidatorUpdate>& actual,
    const std::vector<CometValidatorUpdate>& expected
  ) {
    REQUIRE(actual.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      INFO("validator " << i);
      CHECK(actual[i].publicKey == expected[i].publicKey);
      CHECK(actual[i].power == expected[i].power);
    }
  }
}

TEST_CASE(
  "Snapshot validator sets serialize every inner validator and reject duplicate identities",
  "[regression-validator-snapshot-index]"
) {
  const std::map<uint64_t, std::vector<CometValidatorUpdate>> schedule = rvsiSchedule();

  SECTION("saveSnapshot writes every validator of a set in order, not just the first") {
    const std::string path = SDKTestSuite::createTestDumpPath("rvsiSingleSet");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();

    const std::vector<CometValidatorUpdate> set = rvsiSet({0, 1, 2, 3});
    std::map<uint64_t, std::vector<CometValidatorUpdate>> single;
    single.emplace(0, set);
    const std::string snapshotPath = path + "/single-set";
    rvsiWriteSnapshot(snapshotPath, 0, 0, single);

    state.loadSnapshot(snapshotPath, true, 0, 0);
    std::vector<CometValidatorUpdate> loaded;
    uint64_t loadedHeight = 99;
    state.getValidatorSet(loaded, loadedHeight);
    REQUIRE(loaded.size() == set.size());
    CHECK(loadedHeight == 0);

    const std::string resavedPath = path + "/single-set-resaved";
    state.saveSnapshot(resavedPath);
    const std::map<uint64_t, Bytes> rows = rvsiReadSchedule(resavedPath);
    REQUIRE(rows.size() == 1);
    REQUIRE(rows.count(0) == 1);

    const Bytes expected = rvsiSerialize(set);
    REQUIRE(expected.size() == set.size() * rvsiRecordSize);
    // Baseline writes the outer-index-0 record once per inner iteration
    // (pk0|p0|pk0|p0|pk0|p0|pk0|p0), so this equality fails deterministically
    // without any out-of-bounds access.
    CHECK(rows.at(0) == expected);
    CHECK(rows.at(0).size() == expected.size());
  }

  SECTION("a multi-set schedule round-trips with exact activation heights") {
    const std::string path = SDKTestSuite::createTestDumpPath("rvsiMultiSet");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();

    const std::string snapshotPath = path + "/schedule";
    rvsiWriteSnapshot(snapshotPath, 6, 6'000'000ULL, schedule);
    state.loadSnapshot(snapshotPath, true, 0, 0);
    CHECK(state.getHeight() == 6);
    CHECK(state.getTimeMicros() == 6'000'000ULL);

    // Metadata height 6 selects the outer-index-1, one-validator set.
    std::vector<CometValidatorUpdate> active;
    uint64_t activeHeight = 0;
    state.getValidatorSet(active, activeHeight);
    rvsiRequireSameSet(active, schedule.at(6));
    CHECK(active.size() == 1);
    CHECK(activeHeight == 6);

    const std::string resavedPath = path + "/schedule-resaved";
    state.saveSnapshot(resavedPath);
    const std::map<uint64_t, Bytes> rows = rvsiReadSchedule(resavedPath);
    REQUIRE(rows.size() == schedule.size());
    for (const auto& [setHeight, validators] : schedule) {
      INFO("persisted activation height " << setHeight);
      REQUIRE(rows.count(setHeight) == 1);
      const Bytes expected = rvsiSerialize(validators);
      CHECK(rows.at(setHeight).size() == validators.size() * rvsiRecordSize);
      CHECK(rows.at(setHeight) == expected);
    }
    // The zero-cardinality set must round-trip as an empty row, not be dropped.
    REQUIRE(rows.count(4) == 1);
    CHECK(rows.at(4).empty());

    // Exact activation height for every non-empty set: the newest set whose
    // activation height is not greater than the snapshot height is in effect.
    for (uint64_t height : {0ULL, 2ULL, 6ULL, 8ULL}) {
      const std::string perHeightPath = path + "/activation-" + std::to_string(height);
      rvsiWriteSnapshot(perHeightPath, height, height * 1'000'000ULL, schedule);
      state.loadSnapshot(perHeightPath, true, 0, 0);
      CHECK(state.getHeight() == height);
      std::vector<CometValidatorUpdate> current;
      uint64_t currentHeight = 0;
      state.getValidatorSet(current, currentHeight);
      INFO("activation height " << height);
      rvsiRequireSameSet(current, schedule.at(height));
      CHECK(currentHeight == height);
    }
  }

  SECTION("every active set maps each validator's Comet address to its Ethereum address") {
    const std::string path = SDKTestSuite::createTestDumpPath("rvsiProposerMapping");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();

    const Bytes unknownCometAddress = Comet::getCometAddressFromPubKey(rvsiPubKey(10));
    for (uint64_t height : {0ULL, 2ULL, 6ULL, 8ULL}) {
      const std::string snapshotPath = path + "/mapping-" + std::to_string(height);
      rvsiWriteSnapshot(snapshotPath, height, height * 1'000'000ULL, schedule);
      state.loadSnapshot(snapshotPath, true, 0, 0);

      const std::vector<CometValidatorUpdate>& expected = schedule.at(height);
      for (const CometValidatorUpdate& validator : expected) {
        const Address cometAddress(Comet::getCometAddressFromPubKey(validator.publicKey));
        const Address expectedEth = Secp256k1::toAddress(PubKey(validator.publicKey));
        INFO("activation height " << height);
        CHECK(state.validatorCometAddressToEthAddress(cometAddress) == expectedEth);
      }
      // A Comet address that belongs to no validator of the active set maps to
      // the zero address rather than to a stale neighbouring validator.
      CHECK(state.validatorCometAddressToEthAddress(Address(unknownCometAddress)) == Address());
    }
  }

  SECTION("restored future activation and EVMC coinbase agree with uninterrupted execution") {
    const std::string path = SDKTestSuite::createTestDumpPath("rvsiCoinbase");
    const Options options = SDKTestSuite::getOptionsForTest(path);

    // Uninterrupted execution proxy: a chain that reached activation height 6
    // with the same validator set through State::initChain().
    const std::string proxyPath = SDKTestSuite::createTestDumpPath("rvsiCoinbaseProxy");
    const Options proxyOptions = SDKTestSuite::getOptionsForTest(proxyPath);
    Blockchain proxy(proxyOptions, proxyPath);
    proxy.state().initChain(6, 6, schedule.at(6));
    std::vector<CometValidatorUpdate> proxySet;
    uint64_t proxySetHeight = 0;
    proxy.state().getValidatorSet(proxySet, proxySetHeight);
    REQUIRE(proxy.state().getHeight() == 6);
    REQUIRE(proxy.state().getTimeMicros() == 6'000'000ULL);
    REQUIRE(proxySetHeight == 6);

    // Live chain that has actually executed a block, so its EVMC coinbase holds
    // the block proposer's Ethereum address before the restore.
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    state.initChain(0, 0, rvsiSet({0}));
    Address proposer = Address(Comet::getCometAddressFromPubKey(rvsiPubKey(0)));
    FinalizedBlock block(
      std::move(proposer), Hash(), Hash(), 1'000'000ULL, 1,
      std::vector<std::shared_ptr<TxBlock>>(), Hash(), Hash()
    );
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    REQUIRE_NOTHROW(state.processBlock(block, succeeded, gasUsed, validatorUpdates));
    REQUIRE(succeeded.empty());
    const Address expectedProposer = Secp256k1::toAddress(PubKey(rvsiPubKey(0)));
    REQUIRE(expectedProposer != Address{});
    Bytes expectedExecutedCoinbase(12, 0);
    Utils::appendBytes(expectedExecutedCoinbase, expectedProposer);
    const Bytes executedCoinbase = rvsiCoinbaseWord(state, 1);
    CHECK(executedCoinbase == expectedExecutedCoinbase);

    // Query the genesis proxy after the other State has published a proposer.
    const Bytes proxyCoinbase = rvsiCoinbaseWord(proxy.state(), 6);
    CHECK(proxyCoinbase == Bytes(32, 0));

    const std::string snapshotPath = path + "/future-activation";
    rvsiWriteSnapshot(snapshotPath, 6, 6'000'000ULL, schedule);
    state.loadSnapshot(snapshotPath, true, 0, 0);

    std::vector<CometValidatorUpdate> restoredSet;
    uint64_t restoredSetHeight = 0;
    state.getValidatorSet(restoredSet, restoredSetHeight);
    const Bytes restoredCoinbase = rvsiCoinbaseWord(state, 6);

    CHECK(state.getHeight() == proxy.state().getHeight());
    CHECK(state.getTimeMicros() == proxy.state().getTimeMicros());
    rvsiRequireSameSet(restoredSet, proxySet);
    CHECK(restoredSetHeight == proxySetHeight);
    // The legacy genesis import has the same zero coinbase as the proxy.
    CHECK(restoredCoinbase == Bytes(32, 0));
    CHECK(restoredCoinbase == proxyCoinbase);
    CHECK_FALSE(restoredCoinbase == executedCoinbase);
  }

  SECTION("duplicate validator identities are rejected without mutating live state") {
    const std::string path = SDKTestSuite::createTestDumpPath("rvsiDuplicate");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    state.initChain(3, 3, rvsiSet({0}));
    REQUIRE(state.getHeight() == 3);
    REQUIRE(state.getTimeMicros() == 3'000'000ULL);
    SystemContract* const systemContractBefore = state.getSystemContract();
    REQUIRE(systemContractBefore != nullptr);

    std::vector<CometValidatorUpdate> validatorsBefore;
    uint64_t setHeightBefore = 0;
    state.getValidatorSet(validatorsBefore, setHeightBefore);
    REQUIRE(validatorsBefore.size() == 1);

    const std::string beforePath = path + "/before-duplicate-load";
    state.saveSnapshot(beforePath);
    const std::map<uint64_t, Bytes> beforeRows = rvsiReadSchedule(beforePath);
    REQUIRE(beforeRows.size() == 1);

    // One validatorSets row with the same 33-byte identity twice, with
    // different powers: not a dedup candidate, a corrupt set.
    const std::string duplicatePath = path + "/duplicate-identity";
    {
      DB db(duplicatePath);
      DBBatch metadata;
      metadata.push_back(
        StrConv::stringToBytes("height_"), UintConv::uint64ToBytes(0),
        DBPrefix::snapshotMetadata
      );
      metadata.push_back(
        StrConv::stringToBytes("timeMicros_"), UintConv::uint64ToBytes(0),
        DBPrefix::snapshotMetadata
      );
      metadata.push_back(
        StrConv::stringToBytes("__END__"), Bytes(), DBPrefix::snapshotMetadata
      );
      db.putBatch(metadata);

      const Bytes identity = rvsiPubKey(0);
      Bytes row;
      Utils::appendBytes(row, identity);
      Utils::appendBytes(row, IntConv::int64ToBytes(10));
      Utils::appendBytes(row, identity);
      Utils::appendBytes(row, IntConv::int64ToBytes(20));
      REQUIRE(row.size() == 2 * rvsiRecordSize);

      DBBatch rows;
      rows.push_back(UintConv::uint64ToBytes(0), row, DBPrefix::validatorSets);
      db.putBatch(rows);
    }

    bool rejected = false;
    std::string reason;
    try {
      state.loadSnapshot(duplicatePath, true, 0, 0);
    } catch (const DynamicException& ex) {
      rejected = true;
      reason = ex.what();
    }
    // Baseline accepts the duplicate identity, so this requirement fails there.
    REQUIRE(rejected);
    CHECK(reason.find("duplicate") != std::string::npos);

    CHECK(state.getHeight() == 3);
    CHECK(state.getTimeMicros() == 3'000'000ULL);
    CHECK(state.getSystemContract() == systemContractBefore);
    std::vector<CometValidatorUpdate> validatorsAfter;
    uint64_t setHeightAfter = 0;
    state.getValidatorSet(validatorsAfter, setHeightAfter);
    rvsiRequireSameSet(validatorsAfter, validatorsBefore);
    CHECK(setHeightAfter == setHeightBefore);

    // No partial canonical state: re-persisting the live state must reproduce
    // exactly the rows that existed before the rejected candidate.
    const std::string afterPath = path + "/after-duplicate-load";
    state.saveSnapshot(afterPath);
    const std::map<uint64_t, Bytes> afterRows = rvsiReadSchedule(afterPath);
    REQUIRE(afterRows.size() == beforeRows.size());
    for (const auto& [setHeight, value] : beforeRows) {
      INFO("live activation height " << setHeight);
      REQUIRE(afterRows.count(setHeight) == 1);
      CHECK(afterRows.at(setHeight) == value);
    }
  }

  SECTION("distinct validator identities in one set load in order") {
    const std::string path = SDKTestSuite::createTestDumpPath("rvsiDistinct");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();

    const std::vector<CometValidatorUpdate> set = rvsiSet({0, 1});
    std::map<uint64_t, std::vector<CometValidatorUpdate>> single;
    single.emplace(0, set);
    const std::string snapshotPath = path + "/distinct";
    rvsiWriteSnapshot(snapshotPath, 0, 0, single);

    state.loadSnapshot(snapshotPath, true, 0, 0);
    std::vector<CometValidatorUpdate> loaded;
    uint64_t loadedHeight = 99;
    state.getValidatorSet(loaded, loadedHeight);
    rvsiRequireSameSet(loaded, set);
    CHECK(loadedHeight == 0);
  }
}
