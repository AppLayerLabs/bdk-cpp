// SPDX-License-Identifier: MIT

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/templates/snailtracer.h"
#include "contract/templates/snailtraceroptimized.h"
#include "core/blockchain.h"

#include "../sdktestsuite.hpp"

namespace {

Bytes lifecycleInput(const std::string& signature) {
  auto input = Utils::makeBytes(Utils::sha3(StrConv::stringToBytes(signature)));
  input.resize(4);
  return input;
}

struct NativeLifecycle {
  const Address sender{Hex::toBytes("0x0000000000000000000000000000000000000a01")};
  const Address target{Hex::toBytes("0x0000000000000000000000000000000000000a02")};
  const std::string path;
  const Options options;
  Blockchain chain;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;

  explicit NativeLifecycle(const std::string& name)
    : path(SDKTestSuite::createTestDumpPath(name)),
      options(SDKTestSuite::getOptionsForTest(path)), chain(options, path) {
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1000), uint64_t(0)));
    auto native = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    native->contractType = ContractType::CPP;
    accounts.emplace(target, std::move(native));
  }

  auto context() {
    return ExecutionContext::Builder().storage(slots).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(11).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
  }
};

void checkScene(const DBBatch& actual, const DBBatch& expected) {
  const auto& actualRows = actual.getPuts();
  const auto& expectedRows = expected.getPuts();
  REQUIRE(actualRows.size() == expectedRows.size());
  for (size_t i = 0; i < expectedRows.size(); ++i) {
    INFO("persisted row " << i);
    CHECK(actualRows[i].key == expectedRows[i].key);
    CHECK(actualRows[i].value == expectedRows[i].value);
  }
}

template <typename Tracer, typename Int>
void verifySceneLifecycle(const std::string& name) {
  NativeLifecycle fixture(name);
  auto tracer = std::make_unique<Tracer>(Int(3), Int(2), fixture.target,
                                         fixture.sender, fixture.options.getChainID());
  const Bytes expected = tracer->TraceImage(Int(1));
  REQUIRE(expected.size() == 18);
  const auto snapshot = tracer->dump();
  DB database(fixture.path + "/scene");
  REQUIRE(database.putBatch(snapshot));

  for (bool restored : {false, true}) {
    CAPTURE(restored);
    if (restored) {
      fixture.contracts.at(fixture.target) = std::make_unique<Tracer>(fixture.target, database);
    } else {
      fixture.contracts.emplace(fixture.target, std::move(tracer));
    }
    auto& scene = static_cast<Tracer&>(*fixture.contracts.at(fixture.target));
    checkScene(scene.dump(), snapshot);
    for (const auto outcome : {ContractHost::Outcome::Failure, ContractHost::Outcome::Success}) {
      auto context = fixture.context();
      ContractHost host(nullptr, fixture.chain.storage(), Hash{}, context);
      Gas gas(1'000'000);
      const auto input = lifecycleInput("Benchmark()");
      const auto output = host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
      REQUIRE(output.size() == 96);
      host.finalize(outcome);
      checkScene(scene.dump(), snapshot);
      CHECK(scene.TraceImage(Int(1)) == expected);
    }
  }
}

} // namespace

TEST_CASE("Optimized tracer retains the scene through execution and reload", "[native-lifecycle]") {
  verifySceneLifecycle<SnailTracerOptimized, int136_t>("a3OptimizedScene");
}

TEST_CASE("SnailTracer retains the scene through execution and reload", "[native-lifecycle]") {
  verifySceneLifecycle<SnailTracer, int256_t>("a3SnailScene");
}
