/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

// This regression source has to compile byte-identically against the unpatched
// baseline (whose Comet has no test accessor) and against the current code.
// CometImpl is intentionally private/file-local, so reach the real ABCI
// handler through the existing private member. The dependencies of comet.h are
// included first so that `private` is only redefined for comet.h itself.
#include <boost/process.hpp>
#include "utils/options.h"
#include "utils/logger.h"
#define private public
#include "core/comet.h"
#undef private

#include "net/abci/abcihandler.h"
#include "core/blockchain.h"
#include "utils/dynamicexception.h"
#include "utils/db.h"
#include <filesystem>

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "../sdktestsuite.hpp"

// Regression oracle for the checked range of ABCI timestamps.
//
// The real CometImpl ABCI callbacks are invoked directly (no network, no
// CometBFT process). Every invalid timestamp must be rejected before the
// listener observes anything; the valid boundaries must reach the listener
// with the exact native epoch values. The same source is run on the baseline
// (where the unchecked conversions wrap and the listener is invoked) and on
// the current code (where the callbacks throw before the listener).
namespace abci_timestamp_checked_range {

struct RecordingListener : CometListener {
  int initChainCalls = 0;
  uint64_t genesisSeconds = 0;

  int buildCalls = 0;
  uint64_t prepareTimeNanos = 0;

  int validateCalls = 0;
  uint64_t processTimeNanos = 0;

  int incomingCalls = 0;
  uint64_t finalizeTimeNanos = 0;

  void resetCounters() {
    initChainCalls = 0;
    genesisSeconds = 0;
    buildCalls = 0;
    prepareTimeNanos = 0;
    validateCalls = 0;
    processTimeNanos = 0;
    incomingCalls = 0;
    finalizeTimeNanos = 0;
  }

  void initChain(
    const uint64_t genesisTime, const std::string&, const Bytes&,
    const uint64_t, const std::vector<CometValidatorUpdate>&, Bytes& appHash
  ) override {
    ++initChainCalls;
    genesisSeconds = genesisTime;
    appHash.clear();
  }

  void buildBlockProposal(
    const uint64_t, const CometBlock& block, bool& noChange,
    std::vector<size_t>&, std::vector<Bytes>&
  ) override {
    ++buildCalls;
    prepareTimeNanos = block.timeNanos;
    noChange = true;
  }

  void validateBlockProposal(const CometBlock& block, bool& accept) override {
    ++validateCalls;
    processTimeNanos = block.timeNanos;
    accept = true;
  }

  void incomingBlock(
    std::unique_ptr<CometBlock> block, Bytes& appHash,
    std::vector<CometExecTxResult>& txResults,
    std::vector<CometValidatorUpdate>&
  ) override {
    ++incomingCalls;
    finalizeTimeNanos = block->timeNanos;
    appHash.clear();
    txResults.resize(block->txs.size());
  }
};

// `CometImpl` is file-local to comet.cpp, so the regression reaches the real
// ABCI handler through the existing private implementation pointer. The
// `#define private public` above makes `impl_` visible without adding any
// test-only hook to the production header. `CometImpl` derives publicly from
// ABCIHandler as its first base, so the pointer value is identical.
inline ABCIHandler* abciHandlerOf(Comet& comet) {
  return reinterpret_cast<ABCIHandler*>(comet.impl_.get());
}

inline tendermint::abci::RequestPrepareProposal makePrepareProposal(
  int64_t seconds, int32_t nanos
) {
  tendermint::abci::RequestPrepareProposal req;
  req.set_height(1);
  req.set_max_tx_bytes(1000000);
  req.mutable_time()->set_seconds(seconds);
  req.mutable_time()->set_nanos(nanos);
  return req;
}

inline tendermint::abci::RequestProcessProposal makeProcessProposal(
  int64_t seconds, int32_t nanos
) {
  tendermint::abci::RequestProcessProposal req;
  req.set_height(1);
  req.mutable_time()->set_seconds(seconds);
  req.mutable_time()->set_nanos(nanos);
  return req;
}

inline tendermint::abci::RequestFinalizeBlock makeFinalizeBlock(
  int64_t seconds, int32_t nanos
) {
  tendermint::abci::RequestFinalizeBlock req;
  req.set_height(1);
  req.mutable_time()->set_seconds(seconds);
  req.mutable_time()->set_nanos(nanos);
  return req;
}

inline tendermint::abci::RequestInitChain makeInitChain(
  int64_t seconds, int32_t nanos
) {
  tendermint::abci::RequestInitChain req;
  req.set_chain_id("abci-timestamp-checked-range");
  req.set_initial_height(1);
  req.mutable_time()->set_seconds(seconds);
  req.mutable_time()->set_nanos(nanos);
  return req;
}

inline bool throwsException(const std::function<void()>& fn) {
  try {
    fn();
  } catch (const std::exception&) {
    return true;
  }
  return false;
}

constexpr uint64_t kMaxUint64 = std::numeric_limits<uint64_t>::max();

// seconds=18446744073, nanos=709551615 is exactly UINT64_MAX nanoseconds.
constexpr int64_t kNanosBoundarySeconds = 18446744073LL;
constexpr int32_t kNanosBoundaryNanos = 709551615;
constexpr uint64_t kNanosBoundaryValue = kMaxUint64;

// Largest representable value carrying nanos=999999999: one second below the
// boundary second. (kNanosBoundarySeconds, 999999999) would exceed UINT64_MAX.
constexpr int64_t kTopNanosSeconds = kNanosBoundarySeconds - 1;
constexpr int32_t kTopNanosNanos = 999999999;
constexpr uint64_t kTopNanosValue = 18446744072999999999ULL;

// The boundary second with zero nanos is still exactly representable.
constexpr uint64_t kBoundaryZeroNanosValue = 18446744073000000000ULL;

// First whole-second value whose nanosecond product exceeds UINT64_MAX.
constexpr int64_t kNanosOverflowSeconds = 18446744074LL;

// seconds=18446744073709 is the largest whole second that still fits in
// uint64 microseconds; 18446744073710 overflows.
constexpr int64_t kGenesisBoundarySeconds = 18446744073709LL;
constexpr int64_t kGenesisOverflowSeconds = 18446744073710LL;

} // namespace abci_timestamp_checked_range

// Positive control: every representable boundary and a normal timestamp must
// reach the listener with the exact native epoch value on both trees.
TEST_CASE("Valid ABCI timestamps reach the listener exactly",
          "[abci-timestamp-checked-range]") {
  using namespace abci_timestamp_checked_range;

  const std::string root = SDKTestSuite::createTestDumpPath(
    "AbciTimestampCheckedRangeValid");
  Options options = SDKTestSuite::getOptionsForTest(root);
  RecordingListener listener;
  Comet comet(&listener, "", options);
  ABCIHandler* handler = abciHandlerOf(comet);
  REQUIRE(handler != nullptr);

  // PrepareProposal, normal and exact UINT64_MAX boundary.
  {
    auto req = makePrepareProposal(1700000000LL, 123456789);
    tendermint::abci::ResponsePrepareProposal res;
    handler->prepare_proposal(req, &res);
    CHECK(listener.buildCalls == 1);
    CHECK(listener.prepareTimeNanos == 1700000000123456789ULL);

    auto boundary = makePrepareProposal(
      kNanosBoundarySeconds, kNanosBoundaryNanos);
    tendermint::abci::ResponsePrepareProposal boundaryRes;
    handler->prepare_proposal(boundary, &boundaryRes);
    CHECK(listener.buildCalls == 2);
    CHECK(listener.prepareTimeNanos == kNanosBoundaryValue);

    // Top of the valid nanos range at the largest seconds that can carry it.
    auto topNanos = makePrepareProposal(kTopNanosSeconds, kTopNanosNanos);
    tendermint::abci::ResponsePrepareProposal topNanosRes;
    handler->prepare_proposal(topNanos, &topNanosRes);
    CHECK(listener.buildCalls == 3);
    CHECK(listener.prepareTimeNanos == kTopNanosValue);

    // Boundary second with zero nanos.
    auto boundaryZero = makePrepareProposal(kNanosBoundarySeconds, 0);
    tendermint::abci::ResponsePrepareProposal boundaryZeroRes;
    handler->prepare_proposal(boundaryZero, &boundaryZeroRes);
    CHECK(listener.buildCalls == 4);
    CHECK(listener.prepareTimeNanos == kBoundaryZeroNanosValue);

    // Native epoch zero must be preserved exactly.
    auto epoch = makePrepareProposal(0, 0);
    tendermint::abci::ResponsePrepareProposal epochRes;
    handler->prepare_proposal(epoch, &epochRes);
    CHECK(listener.buildCalls == 5);
    CHECK(listener.prepareTimeNanos == 0ULL);
  }

  // ProcessProposal, normal and boundary.
  {
    auto req = makeProcessProposal(1700000000LL, 123456789);
    tendermint::abci::ResponseProcessProposal res;
    handler->process_proposal(req, &res);
    CHECK(listener.validateCalls == 1);
    CHECK(listener.processTimeNanos == 1700000000123456789ULL);

    auto boundary = makeProcessProposal(
      kNanosBoundarySeconds, kNanosBoundaryNanos);
    tendermint::abci::ResponseProcessProposal boundaryRes;
    handler->process_proposal(boundary, &boundaryRes);
    CHECK(listener.validateCalls == 2);
    CHECK(listener.processTimeNanos == kNanosBoundaryValue);

    auto topNanos = makeProcessProposal(kTopNanosSeconds, kTopNanosNanos);
    tendermint::abci::ResponseProcessProposal topNanosRes;
    handler->process_proposal(topNanos, &topNanosRes);
    CHECK(listener.validateCalls == 3);
    CHECK(listener.processTimeNanos == kTopNanosValue);

    auto boundaryZero = makeProcessProposal(kNanosBoundarySeconds, 0);
    tendermint::abci::ResponseProcessProposal boundaryZeroRes;
    handler->process_proposal(boundaryZero, &boundaryZeroRes);
    CHECK(listener.validateCalls == 4);
    CHECK(listener.processTimeNanos == kBoundaryZeroNanosValue);

    auto epoch = makeProcessProposal(0, 0);
    tendermint::abci::ResponseProcessProposal epochRes;
    handler->process_proposal(epoch, &epochRes);
    CHECK(listener.validateCalls == 5);
    CHECK(listener.processTimeNanos == 0ULL);
  }

  // FinalizeBlock, normal and boundary.
  {
    auto req = makeFinalizeBlock(1700000000LL, 123456789);
    tendermint::abci::ResponseFinalizeBlock res;
    handler->finalize_block(req, &res);
    CHECK(listener.incomingCalls == 1);
    CHECK(listener.finalizeTimeNanos == 1700000000123456789ULL);

    auto boundary = makeFinalizeBlock(
      kNanosBoundarySeconds, kNanosBoundaryNanos);
    tendermint::abci::ResponseFinalizeBlock boundaryRes;
    handler->finalize_block(boundary, &boundaryRes);
    CHECK(listener.incomingCalls == 2);
    CHECK(listener.finalizeTimeNanos == kNanosBoundaryValue);

    auto topNanos = makeFinalizeBlock(kTopNanosSeconds, kTopNanosNanos);
    tendermint::abci::ResponseFinalizeBlock topNanosRes;
    handler->finalize_block(topNanos, &topNanosRes);
    CHECK(listener.incomingCalls == 3);
    CHECK(listener.finalizeTimeNanos == kTopNanosValue);

    auto boundaryZero = makeFinalizeBlock(kNanosBoundarySeconds, 0);
    tendermint::abci::ResponseFinalizeBlock boundaryZeroRes;
    handler->finalize_block(boundaryZero, &boundaryZeroRes);
    CHECK(listener.incomingCalls == 4);
    CHECK(listener.finalizeTimeNanos == kBoundaryZeroNanosValue);

    auto epoch = makeFinalizeBlock(0, 0);
    tendermint::abci::ResponseFinalizeBlock epochRes;
    handler->finalize_block(epoch, &epochRes);
    CHECK(listener.incomingCalls == 5);
    CHECK(listener.finalizeTimeNanos == 0ULL);
  }

  // InitChain, normal and the largest non-overflowing whole second.
  {
    auto req = makeInitChain(1700000000LL, 0);
    tendermint::abci::ResponseInitChain res;
    handler->init_chain(req, &res);
    CHECK(listener.initChainCalls == 1);
    CHECK(listener.genesisSeconds == 1700000000ULL);

    auto boundary = makeInitChain(kGenesisBoundarySeconds, 0);
    tendermint::abci::ResponseInitChain boundaryRes;
    handler->init_chain(boundary, &boundaryRes);
    CHECK(listener.initChainCalls == 2);
    CHECK(listener.genesisSeconds ==
          static_cast<uint64_t>(kGenesisBoundarySeconds));

    // The genesis handler ignores nanos, so the top of the nanosecond domain is
    // a valid genesis time and must be accepted unchanged. The first whole
    // second whose nanosecond product overflows UINT64_MAX (kNanosOverflowSeconds)
    // still fits the uint64 microsecond domain and must also be accepted here;
    // this pins the genesis boundary as the microsecond boundary, not the
    // nanosecond one the block callbacks use.
    auto boundaryWithNanos = makeInitChain(
      kNanosBoundarySeconds, kNanosBoundaryNanos);
    tendermint::abci::ResponseInitChain boundaryWithNanosRes;
    handler->init_chain(boundaryWithNanos, &boundaryWithNanosRes);
    CHECK(listener.initChainCalls == 3);
    CHECK(listener.genesisSeconds ==
          static_cast<uint64_t>(kNanosBoundarySeconds));

    auto nanosOverflowSecond = makeInitChain(kNanosOverflowSeconds, 0);
    tendermint::abci::ResponseInitChain nanosOverflowSecondRes;
    handler->init_chain(nanosOverflowSecond, &nanosOverflowSecondRes);
    CHECK(listener.initChainCalls == 4);
    CHECK(listener.genesisSeconds ==
          static_cast<uint64_t>(kNanosOverflowSeconds));
  }
}

// PrepareProposal: negative seconds, nanos=-1, nanos=1000000000 and every
// seconds*1e9+nano overflow shape (including the exact boundary) must be
// rejected before buildBlockProposal is called.
TEST_CASE("PrepareProposal rejects invalid timestamps before the listener",
          "[abci-timestamp-checked-range]") {
  using namespace abci_timestamp_checked_range;

  const std::string root = SDKTestSuite::createTestDumpPath(
    "AbciTimestampCheckedRangePrepare");
  Options options = SDKTestSuite::getOptionsForTest(root);
  RecordingListener listener;
  Comet comet(&listener, "", options);
  ABCIHandler* handler = abciHandlerOf(comet);
  REQUIRE(handler != nullptr);

  const std::vector<std::pair<int64_t, int32_t>> invalid = {
    {-1, 0},
    {1, -1},
    {1, 1000000000},
    {std::numeric_limits<int64_t>::max(), 0},
    // Exact arithmetic overflow boundary: UINT64_MAX + 1 nanoseconds.
    {18446744073LL, 709551616},
    // Whole-second product already exceeds UINT64_MAX.
    {kNanosOverflowSeconds, 0},
    // Nanos term is what pushes the boundary second over UINT64_MAX; a guard
    // that ignored the nanos term would wrongly accept this.
    {18446744073LL, 999999999},
  };
  for (const auto& [seconds, nanos] : invalid) {
    listener.resetCounters();
    auto req = makePrepareProposal(seconds, nanos);
    tendermint::abci::ResponsePrepareProposal res;
    const bool rejected = throwsException(
      [&] { handler->prepare_proposal(req, &res); });
    CHECK(rejected);
    CHECK(listener.buildCalls == 0);
    CHECK(listener.prepareTimeNanos == 0);
  }
}

// ProcessProposal: the same invalid shapes, including the exact overflow
// boundary, must be rejected before validateBlockProposal is called.
TEST_CASE("ProcessProposal rejects invalid timestamps before the listener",
          "[abci-timestamp-checked-range]") {
  using namespace abci_timestamp_checked_range;

  const std::string root = SDKTestSuite::createTestDumpPath(
    "AbciTimestampCheckedRangeProcess");
  Options options = SDKTestSuite::getOptionsForTest(root);
  RecordingListener listener;
  Comet comet(&listener, "", options);
  ABCIHandler* handler = abciHandlerOf(comet);
  REQUIRE(handler != nullptr);

  const std::vector<std::pair<int64_t, int32_t>> invalid = {
    {-1, 0},
    {1, -1},
    {1, 1000000000},
    {std::numeric_limits<int64_t>::max(), 0},
    // Exact arithmetic overflow boundary: UINT64_MAX + 1 nanoseconds.
    {18446744073LL, 709551616},
    // Whole-second product already exceeds UINT64_MAX.
    {kNanosOverflowSeconds, 0},
    // Nanos term is what pushes the boundary second over UINT64_MAX; a guard
    // that ignored the nanos term would wrongly accept this.
    {18446744073LL, 999999999},
  };
  for (const auto& [seconds, nanos] : invalid) {
    listener.resetCounters();
    auto req = makeProcessProposal(seconds, nanos);
    tendermint::abci::ResponseProcessProposal res;
    const bool rejected = throwsException(
      [&] { handler->process_proposal(req, &res); });
    CHECK(rejected);
    CHECK(listener.validateCalls == 0);
    CHECK(listener.processTimeNanos == 0);
  }
}

// FinalizeBlock: the same invalid shapes, including the exact overflow
// boundary, must be rejected before incomingBlock (and therefore any
// state/hash mutation) is reached.
TEST_CASE("FinalizeBlock rejects invalid timestamps before the listener",
          "[abci-timestamp-checked-range]") {
  using namespace abci_timestamp_checked_range;

  const std::string root = SDKTestSuite::createTestDumpPath(
    "AbciTimestampCheckedRangeFinalize");
  Options options = SDKTestSuite::getOptionsForTest(root);
  RecordingListener listener;
  Comet comet(&listener, "", options);
  ABCIHandler* handler = abciHandlerOf(comet);
  REQUIRE(handler != nullptr);

  const std::vector<std::pair<int64_t, int32_t>> invalid = {
    {-1, 0},
    {1, -1},
    {1, 1000000000},
    {std::numeric_limits<int64_t>::max(), 0},
    // Exact arithmetic overflow boundary: UINT64_MAX + 1 nanoseconds.
    {18446744073LL, 709551616},
    // Whole-second product already exceeds UINT64_MAX.
    {kNanosOverflowSeconds, 0},
    // Nanos term is what pushes the boundary second over UINT64_MAX; a guard
    // that ignored the nanos term would wrongly accept this.
    {18446744073LL, 999999999},
  };
  for (const auto& [seconds, nanos] : invalid) {
    listener.resetCounters();
    auto req = makeFinalizeBlock(seconds, nanos);
    tendermint::abci::ResponseFinalizeBlock res;
    const bool rejected = throwsException(
      [&] { handler->finalize_block(req, &res); });
    CHECK(rejected);
    CHECK(listener.incomingCalls == 0);
    CHECK(listener.finalizeTimeNanos == 0);
  }
}

// InitChain: negative genesis seconds and seconds that overflow the uint64
// microsecond domain must be rejected before the listener (and thus before
// State::resetState / snapshot load) is reached.
TEST_CASE("InitChain rejects invalid genesis seconds before the listener",
          "[abci-timestamp-checked-range]") {
  using namespace abci_timestamp_checked_range;

  const std::string root = SDKTestSuite::createTestDumpPath(
    "AbciTimestampCheckedRangeInit");
  Options options = SDKTestSuite::getOptionsForTest(root);
  RecordingListener listener;
  Comet comet(&listener, "", options);
  ABCIHandler* handler = abciHandlerOf(comet);
  REQUIRE(handler != nullptr);

  const std::vector<int64_t> invalid = {
    -1,
    kGenesisOverflowSeconds,
  };
  for (int64_t seconds : invalid) {
    listener.resetCounters();
    auto req = makeInitChain(seconds, 0);
    tendermint::abci::ResponseInitChain res;
    const bool rejected = throwsException(
      [&] { handler->init_chain(req, &res); });
    CHECK(rejected);
    CHECK(listener.initChainCalls == 0);
    CHECK(listener.genesisSeconds == 0);
  }
}

// Direct State::initChain guard: a supported caller (Blockchain) can reach it
// with a raw uint64 seconds value, so the multiply must not wrap.
TEST_CASE("State::initChain rejects overflowing genesis seconds",
          "[abci-timestamp-checked-range]") {
  using namespace abci_timestamp_checked_range;

  const std::string root = SDKTestSuite::createTestDumpPath(
    "AbciTimestampCheckedRangeState");
  Blockchain chain(
    SDKTestSuite::getOptionsForTest(root),
    "abci-timestamp-checked-range");

  // Positive control: the largest representable whole second must not throw,
  // so the rejection below is attributable to the overflow guard, not to some
  // unrelated State::initChain precondition.
  bool boundaryAccepted = true;
  try {
    chain.state().initChain(
      0, static_cast<uint64_t>(kGenesisBoundarySeconds),
      std::vector<CometValidatorUpdate>{}, "");
  } catch (const std::exception&) {
    boundaryAccepted = false;
  }
  CHECK(boundaryAccepted);

  bool rejected = false;
  try {
    chain.state().initChain(
      0, static_cast<uint64_t>(kGenesisOverflowSeconds),
      std::vector<CometValidatorUpdate>{}, "");
  } catch (const DynamicException&) {
    rejected = true;
  }
  CHECK(rejected);
}


TEST_CASE("Noncanonical genesis nanos reject before real State reset", "[regression][genesis-nanos]") {
  using namespace abci_timestamp_checked_range;
  struct Chain:Blockchain {
    int initializations=0;
    explicit Chain(const Options& options):Blockchain(options,"invalid-genesis-nanos") {}
    void initChain(uint64_t time,const std::string& id,const Bytes& app,uint64_t height,
      const std::vector<CometValidatorUpdate>& validators,Bytes& hash) override {
      ++initializations;Blockchain::initChain(time,id,app,height,validators,hash);
    }
  };
  const auto readRows=[](const std::string& path) {
    DB db(path);std::vector<std::pair<Bytes,Bytes>> result;
    for(const auto& row:db.getBatch(Bytes{})) result.emplace_back(row.key,row.value);
    return result;
  };
  const auto validator=Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  for(int32_t nanos:{-1,1'000'000'000}) {
    DYNAMIC_SECTION("nanos="<<nanos) {
      const auto root=std::filesystem::absolute("abci_timestamp-genesis-nanos-"+std::to_string(nanos)).string();
      const auto options=SDKTestSuite::getOptionsForTest(root);
      Chain chain(options);chain.state().initChain(7,1'700'000'000ULL,{{validator,10}});
      chain.state().saveSnapshot(root+"/before");const auto before=readRows(root+"/before");
      Comet comet(&chain,"invalid-genesis-nanos",options);auto* handler=abciHandlerOf(comet);
      auto request=makeInitChain(1'700'000'000,nanos);request.set_chain_id(std::to_string(options.getChainID()));
      auto* update=request.add_validators();update->set_power(10);
      update->mutable_pub_key()->set_secp256k1(std::string(validator.begin(),validator.end()));
      tendermint::abci::ResponseInitChain response;
      const bool rejected=throwsException([&] {handler->init_chain(request,&response);});
      INFO("nanos="<<nanos<<" callback_count="<<chain.initializations<<" height="<<chain.state().getHeight());
      CHECK(rejected);CHECK(chain.initializations==0);CHECK(chain.state().getHeight()==7);
      CHECK(chain.state().getTimeMicros()==1'700'000'000'000'000ULL);
      chain.state().saveSnapshot(root+"/after");CHECK(readRows(root+"/after")==before);
    }
  }
}
