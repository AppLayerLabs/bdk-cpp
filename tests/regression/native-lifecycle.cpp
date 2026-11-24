// SPDX-License-Identifier: MIT

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/templates/randomnesstest.h"
#include "contract/templates/snailtracer.h"
#include "contract/templates/snailtraceroptimized.h"
#include "contract/templates/standards/erc721uristorage.h"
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

class LifecycleUriFixture : public ERC721URIStorage {
public:
  explicit LifecycleUriFixture(const Address& address, const Address& owner, uint64_t chainId)
    : DynamicContract("LifecycleUriFixture", address, owner, chainId),
      ERC721("LifecycleUriFixture", "Test", "TST", address, owner, chainId),
      ERC721URIStorage("LifecycleUriFixture", "Test", "TST", address, owner, chainId) {
    registerSetter();
  }

  LifecycleUriFixture(const Address& address, const DB& db)
    : DynamicContract(address, db), ERC721(address, db), ERC721URIStorage(address, db) {
    registerSetter();
  }

  void createFixtureToken() {
    // The fixture owns its own token. Only the URI mutations are under test.
    (void)ERC721::update_(getCaller(), uint256_t(7), Address{});
  }

  void setFixtureURI(const std::string& uri) { setTokenURI_(uint256_t(7), uri); }

private:
  void registerSetter() {
    registerMemberFunctions(
      std::make_tuple("setFixtureURI", &LifecycleUriFixture::setFixtureURI, FunctionTypes::NonPayable, this),
      std::make_tuple("createFixtureToken", &LifecycleUriFixture::createFixtureToken, FunctionTypes::NonPayable, this));
  }
};

} // namespace

TEST_CASE("Optimized tracer retains the scene through execution and reload", "[native-lifecycle]") {
  verifySceneLifecycle<SnailTracerOptimized, int136_t>("a3OptimizedScene");
}

TEST_CASE("RandomnessTest rolls back its staged value before and after reload", "[native-lifecycle]") {
  NativeLifecycle fixture("a3Randomness");
  auto contract = std::make_unique<RandomnessTest>(fixture.target, fixture.sender, fixture.options.getChainID());
  REQUIRE(contract->getRandom() == 0);
  fixture.contracts.emplace(fixture.target, std::move(contract));
  DB database(fixture.path + "/randomness");

  auto stage = [&](RandomnessTest& object, uint256_t seed, ContractHost::Outcome outcome) {
    const Hash randomSeed(seed);
    const auto expected = RandomGen(randomSeed)();
    const auto original = object.getRandom();
    REQUIRE(expected != original);
    auto context = fixture.context();
    ContractHost host(nullptr, fixture.chain.storage(), randomSeed, context);
    Gas gas(1'000'000);
    const auto input = lifecycleInput("setRandom()");
    const auto output = host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    REQUIRE(output == Utils::makeBytes(UintConv::uint256ToBytes(expected)));
    REQUIRE(object.getRandom() == expected);
    host.finalize(outcome);
    const auto retained = outcome == ContractHost::Outcome::Success ? expected : original;
    CHECK(object.getRandom() == retained);
    return retained;
  };

  auto& created = static_cast<RandomnessTest&>(*fixture.contracts.at(fixture.target));
  const auto first = stage(created, 1, ContractHost::Outcome::Success);
  stage(created, 2, ContractHost::Outcome::Failure);
  REQUIRE(database.putBatch(created.dump()));

  auto reloaded = std::make_unique<RandomnessTest>(fixture.target, database);
  REQUIRE(reloaded->getRandom() == first);
  fixture.contracts.at(fixture.target) = std::move(reloaded);
  auto& restored = static_cast<RandomnessTest&>(*fixture.contracts.at(fixture.target));
  stage(restored, 3, ContractHost::Outcome::Failure);
  const auto last = stage(restored, 4, ContractHost::Outcome::Success);
  REQUIRE(database.putBatch(restored.dump()));
  CHECK(RandomnessTest(fixture.target, database).getRandom() == last);
}

TEST_CASE("SnailTracer retains the scene through execution and reload", "[native-lifecycle]") {
  verifySceneLifecycle<SnailTracer, int256_t>("a3SnailScene");
}

TEST_CASE("Inherited token URI commits and rolls back before and after reload",
          "[native-lifecycle]") {
  NativeLifecycle fixture("a3TokenURI");
  const uint256_t id = 7;
  auto created = std::make_unique<LifecycleUriFixture>(fixture.target, fixture.sender,
                                                fixture.options.getChainID());
  fixture.contracts.emplace(fixture.target, std::move(created));
  DB db(fixture.path + "/uris");
  {
    auto ctx = fixture.context();
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
    Gas gas(1'000'000);
    const auto input = lifecycleInput("createFixtureToken()");
    host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    host.finalize(ContractHost::Outcome::Success);
  }

  auto update = [&](LifecycleUriFixture& object, const std::string& uri, ContractHost::Outcome outcome) {
    const auto before = object.tokenURI(id);
    auto ctx = fixture.context();
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
    Gas gas(1'000'000);
    auto input = lifecycleInput("setFixtureURI(string)");
    Utils::appendBytes(input, ABI::Encoder::encodeData(uri));
    host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    REQUIRE(object.tokenURI(id) == uri);
    host.finalize(outcome);
    CHECK(object.tokenURI(id) == (outcome == ContractHost::Outcome::Success ? uri : before));
  };

  auto& newToken = dynamic_cast<LifecycleUriFixture&>(*fixture.contracts.at(fixture.target));
  update(newToken, "fixture:initial", ContractHost::Outcome::Success);
  update(newToken, "fixture:discard-created", ContractHost::Outcome::Failure);
  REQUIRE(db.putBatch(newToken.dump()));

  auto restored = std::make_unique<LifecycleUriFixture>(fixture.target, db);
  REQUIRE(restored->tokenURI(id) == "fixture:initial");
  fixture.contracts.at(fixture.target) = std::move(restored);
  auto& loaded = dynamic_cast<LifecycleUriFixture&>(*fixture.contracts.at(fixture.target));
  update(loaded, "fixture:discard-loaded", ContractHost::Outcome::Failure);
  update(loaded, "fixture:committed-loaded", ContractHost::Outcome::Success);
  REQUIRE(db.putBatch(loaded.dump()));
  CHECK(LifecycleUriFixture(fixture.target, db).tokenURI(id) == "fixture:committed-loaded");
}
