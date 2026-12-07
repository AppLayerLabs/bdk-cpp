// SPDX-License-Identifier: MIT

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/templates/randomnesstest.h"
#include "contract/templates/throwtestC.h"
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

  auto context(int64_t height = 11) {
    return ExecutionContext::Builder().storage(slots).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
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

thread_local std::string* cachedFixtureURI = nullptr;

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

  void createSecondFixtureToken() {
    (void)ERC721::update_(getCaller(), uint256_t(8), Address{});
  }

  void setFixtureURI(const std::string& uri) { setTokenURI_(uint256_t(7), uri); }
  void setSecondFixtureURI(const std::string& uri) { setTokenURI_(uint256_t(8), uri); }
  void cacheFixtureURI() { cachedFixtureURI = &_tokenURIs.at(uint256_t(7)); }
  void assignExistingFixtureURI(const std::string& uri) {
    _tokenURIs.insert_or_assign(uint256_t(7), uri);
  }
  void writeCachedFixtureURI(const std::string& uri) {
    if (cachedFixtureURI == nullptr) throw DynamicException("URI alias was not cached");
    *cachedFixtureURI = uri;
  }

private:
  void registerSetter() {
    registerMemberFunctions(
      std::make_tuple("setFixtureURI", &LifecycleUriFixture::setFixtureURI, FunctionTypes::NonPayable, this),
      std::make_tuple("createFixtureToken", &LifecycleUriFixture::createFixtureToken, FunctionTypes::NonPayable, this),
      std::make_tuple("createSecondFixtureToken", &LifecycleUriFixture::createSecondFixtureToken, FunctionTypes::NonPayable, this),
      std::make_tuple("setSecondFixtureURI", &LifecycleUriFixture::setSecondFixtureURI, FunctionTypes::NonPayable, this),
      std::make_tuple("cacheFixtureURI", &LifecycleUriFixture::cacheFixtureURI, FunctionTypes::NonPayable, this),
      std::make_tuple("assignExistingFixtureURI", &LifecycleUriFixture::assignExistingFixtureURI, FunctionTypes::NonPayable, this),
      std::make_tuple("writeCachedFixtureURI", &LifecycleUriFixture::writeCachedFixtureURI, FunctionTypes::NonPayable, this));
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

TEST_CASE("Loaded native fields retain legacy height-10 rollback behavior",
          "[legacy-rollback-boundary]") {
  SECTION("RandomnessTest loaded scalar") {
    NativeLifecycle fixture("legacyRandomness");
    RandomnessTest initial(fixture.target, fixture.sender, fixture.options.getChainID());
    DB db(fixture.path + "/randomness");
    REQUIRE(db.putBatch(initial.dump()));
    fixture.contracts.emplace(fixture.target, std::make_unique<RandomnessTest>(fixture.target, db));
    auto& loaded = dynamic_cast<RandomnessTest&>(*fixture.contracts.at(fixture.target));
    const Hash randomSeed(uint256_t(9));
    auto ctx = fixture.context(10);
    ContractHost host(nullptr, fixture.chain.storage(), randomSeed, ctx);
    Gas gas(1'000'000);
    const auto input = lifecycleInput("setRandom()");
    host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    const auto staged = loaded.getRandom();
    REQUIRE(staged != 0);
    host.finalize(ContractHost::Outcome::Failure);
    CHECK(loaded.getRandom() == staged);
  }

  SECTION("ThrowTestC loaded scalar") {
    NativeLifecycle fixture("legacyThrowC");
    ThrowTestC initial(fixture.target, fixture.sender, fixture.options.getChainID());
    DB db(fixture.path + "/throwc");
    REQUIRE(db.putBatch(initial.dump()));
    fixture.contracts.emplace(fixture.target, std::make_unique<ThrowTestC>(fixture.target, db));
    auto& loaded = dynamic_cast<ThrowTestC&>(*fixture.contracts.at(fixture.target));
    auto ctx = fixture.context(10);
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
    Gas gas(1'000'000);
    auto input = lifecycleInput("setNumC(uint8)");
    Utils::appendBytes(input, ABI::Encoder::encodeData<uint8_t>(7));
    host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    REQUIRE(loaded.getNumC() == 7);
    host.finalize(ContractHost::Outcome::Failure);
    CHECK(loaded.getNumC() == 7);
  }

  SECTION("ERC721URIStorage loaded URI") {
    NativeLifecycle fixture("legacyURI");
    fixture.contracts.emplace(fixture.target, std::make_unique<LifecycleUriFixture>(
      fixture.target, fixture.sender, fixture.options.getChainID()));
    auto call = [&](const std::string& signature, const std::string& argument,
                    ContractHost::Outcome outcome, int64_t height) {
      auto ctx = fixture.context(height);
      ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
      Gas gas(1'000'000);
      auto input = lifecycleInput(signature);
      if (!argument.empty()) Utils::appendBytes(input, ABI::Encoder::encodeData(argument));
      host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
      host.finalize(outcome);
    };
    call("createFixtureToken()", "", ContractHost::Outcome::Success, 10);
    call("setFixtureURI(string)", "uri:committed", ContractHost::Outcome::Success, 10);
    DB db(fixture.path + "/uris");
    REQUIRE(db.putBatch(fixture.contracts.at(fixture.target)->dump()));
    fixture.contracts.at(fixture.target) = std::make_unique<LifecycleUriFixture>(fixture.target, db);
    auto& loaded = dynamic_cast<LifecycleUriFixture&>(*fixture.contracts.at(fixture.target));
    REQUIRE(loaded.tokenURI(uint256_t(7)) == "uri:committed");
    call("setFixtureURI(string)", "uri:legacy-discard", ContractHost::Outcome::Failure, 10);
    // The untouched base clears this URI on a discarded loaded mutation.
    // The defect is retained at height 10 to preserve historical replay.
    CHECK(loaded.tokenURI(uint256_t(7)) == "");
  }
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

TEST_CASE("Discarded URI on one loaded token cannot taint another token commit",
          "[uri-cross-key-edge]") {
  NativeLifecycle fixture("uriCrossKey");
  fixture.contracts.emplace(fixture.target, std::make_unique<LifecycleUriFixture>(
    fixture.target, fixture.sender, fixture.options.getChainID()));
  DB db(fixture.path + "/uris");
  auto call = [&](const std::string& signature, const std::string& argument,
                  ContractHost::Outcome outcome) {
    auto ctx = fixture.context();
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
    Gas gas(1'000'000);
    auto input = lifecycleInput(signature);
    if (!argument.empty()) Utils::appendBytes(input, ABI::Encoder::encodeData(argument));
    host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    host.finalize(outcome);
  };

  call("createFixtureToken()", "", ContractHost::Outcome::Success);
  call("createSecondFixtureToken()", "", ContractHost::Outcome::Success);
  call("setFixtureURI(string)", "uri:first", ContractHost::Outcome::Success);
  call("setSecondFixtureURI(string)", "uri:second", ContractHost::Outcome::Success);
  REQUIRE(db.putBatch(fixture.contracts.at(fixture.target)->dump()));
  fixture.contracts.at(fixture.target) = std::make_unique<LifecycleUriFixture>(fixture.target, db);
  auto& loaded = dynamic_cast<LifecycleUriFixture&>(*fixture.contracts.at(fixture.target));
  REQUIRE(loaded.tokenURI(uint256_t(7)) == "uri:first");
  REQUIRE(loaded.tokenURI(uint256_t(8)) == "uri:second");

  call("setFixtureURI(string)", "uri:discard", ContractHost::Outcome::Failure);
  CHECK(loaded.tokenURI(uint256_t(7)) == "uri:first");
  call("setSecondFixtureURI(string)", "uri:committed", ContractHost::Outcome::Success);
  CHECK(loaded.tokenURI(uint256_t(7)) == "uri:first");
  CHECK(loaded.tokenURI(uint256_t(8)) == "uri:committed");
  REQUIRE(db.putBatch(loaded.dump()));
  LifecycleUriFixture persisted(fixture.target, db);
  CHECK(persisted.tokenURI(uint256_t(7)) == "uri:first");
  CHECK(persisted.tokenURI(uint256_t(8)) == "uri:committed");
}

TEST_CASE("Loaded scalar rollback cannot poison another contract's commit",
          "[scalar-cross-contract-edge]") {
  NativeLifecycle fixture("scalarCrossContract");
  const Address other{Hex::toBytes("0x0000000000000000000000000000000000000a03")};
  auto native = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
  native->contractType = ContractType::CPP;
  fixture.accounts.emplace(other, std::move(native));
  fixture.contracts.emplace(fixture.target, std::make_unique<RandomnessTest>(
    fixture.target, fixture.sender, fixture.options.getChainID()));
  fixture.contracts.emplace(other, std::make_unique<ThrowTestC>(
    other, fixture.sender, fixture.options.getChainID()));

  auto callRandom = [&](uint256_t seed, ContractHost::Outcome outcome) {
    const Hash randomSeed(seed);
    auto ctx = fixture.context(11);
    ContractHost host(nullptr, fixture.chain.storage(), randomSeed, ctx);
    Gas gas(1'000'000);
    const auto input = lifecycleInput("setRandom()");
    host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    const auto staged = RandomGen(randomSeed)();
    REQUIRE(static_cast<RandomnessTest&>(*fixture.contracts.at(fixture.target)).getRandom() == staged);
    host.finalize(outcome);
    return staged;
  };
  auto callThrowC = [&](uint8_t value, ContractHost::Outcome outcome) {
    auto ctx = fixture.context(11);
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
    Gas gas(1'000'000);
    auto input = lifecycleInput("setNumC(uint8)");
    Utils::appendBytes(input, ABI::Encoder::encodeData(value));
    host.stage(EncodedCallMessage(fixture.sender, other, gas, uint256_t(0), input));
    REQUIRE(static_cast<ThrowTestC&>(*fixture.contracts.at(other)).getNumC() == value);
    host.finalize(outcome);
  };

  const auto committedRandom = callRandom(1, ContractHost::Outcome::Success);
  callThrowC(5, ContractHost::Outcome::Success);
  DB db(fixture.path + "/scalars");
  REQUIRE(db.putBatch(fixture.contracts.at(fixture.target)->dump()));
  REQUIRE(db.putBatch(fixture.contracts.at(other)->dump()));
  fixture.contracts.at(fixture.target) = std::make_unique<RandomnessTest>(fixture.target, db);
  fixture.contracts.at(other) = std::make_unique<ThrowTestC>(other, db);
  auto& random = static_cast<RandomnessTest&>(*fixture.contracts.at(fixture.target));
  auto& throwC = static_cast<ThrowTestC&>(*fixture.contracts.at(other));
  REQUIRE(random.getRandom() == committedRandom);
  REQUIRE(throwC.getNumC() == 5);

  const auto discardedRandom = callRandom(2, ContractHost::Outcome::Failure);
  REQUIRE(discardedRandom != committedRandom);
  REQUIRE(random.getRandom() == committedRandom);
  callThrowC(9, ContractHost::Outcome::Success);
  CHECK(random.getRandom() == committedRandom);
  CHECK(throwC.getNumC() == 9);

  callThrowC(12, ContractHost::Outcome::Failure);
  REQUIRE(throwC.getNumC() == 9);
  const auto nextRandom = callRandom(3, ContractHost::Outcome::Success);
  REQUIRE(nextRandom != committedRandom);
  CHECK(random.getRandom() == nextRandom);
  CHECK(throwC.getNumC() == 9);

  REQUIRE(db.putBatch(random.dump()));
  REQUIRE(db.putBatch(throwC.dump()));
  CHECK(RandomnessTest(fixture.target, db).getRandom() == nextRandom);
  CHECK(ThrowTestC(other, db).getNumC() == 9);
}

TEST_CASE("Historical loaded scalar snapshot crosses into height-11 rollback",
          "[scalar-boundary-edge]") {
  NativeLifecycle fixture("scalarBoundary");
  fixture.contracts.emplace(fixture.target, std::make_unique<ThrowTestC>(
    fixture.target, fixture.sender, fixture.options.getChainID()));
  auto call = [&](uint8_t value, int64_t height, ContractHost::Outcome outcome) {
    auto ctx = fixture.context(height);
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
    Gas gas(1'000'000);
    auto input = lifecycleInput("setNumC(uint8)");
    Utils::appendBytes(input, ABI::Encoder::encodeData(value));
    host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
    REQUIRE(static_cast<ThrowTestC&>(*fixture.contracts.at(fixture.target)).getNumC() == value);
    host.finalize(outcome);
  };
  call(3, 10, ContractHost::Outcome::Success);
  DB db(fixture.path + "/scalar");
  REQUIRE(db.putBatch(fixture.contracts.at(fixture.target)->dump()));
  fixture.contracts.at(fixture.target) = std::make_unique<ThrowTestC>(fixture.target, db);
  auto& legacy = static_cast<ThrowTestC&>(*fixture.contracts.at(fixture.target));
  REQUIRE(legacy.getNumC() == 3);

  call(7, 10, ContractHost::Outcome::Failure);
  REQUIRE(legacy.getNumC() == 7);
  REQUIRE(db.putBatch(legacy.dump()));
  fixture.contracts.at(fixture.target) = std::make_unique<ThrowTestC>(fixture.target, db);
  auto& activated = static_cast<ThrowTestC&>(*fixture.contracts.at(fixture.target));
  REQUIRE(activated.getNumC() == 7);

  call(8, 11, ContractHost::Outcome::Failure);
  REQUIRE(activated.getNumC() == 7);
  call(9, 11, ContractHost::Outcome::Success);
  CHECK(activated.getNumC() == 9);
  REQUIRE(db.putBatch(activated.dump()));
  CHECK(ThrowTestC(fixture.target, db).getNumC() == 9);
}

// A raw reference into a native map that a contract keeps across
// transactions (here the thread_local cachedFixtureURI, taken by at() in an
// earlier transaction) is rollback-protected only up to height 10. From
// height 11 that protection is given up on purpose; heights up to 10 keep
// it, so that historical blocks replay with their original result. A
// height-11 host scopes map rollback to its own transaction, so a write made
// only through an alias retained from an earlier transaction is not undone
// when the height-11 transaction fails. No shipped contract retains such an
// alias. Height 10 keeps the full legacy promise below.
TEST_CASE("URI alias retained across activation rolls back later raw alias writes",
          "[uri-alias-activation-edge][retained-alias-h11]") {
  cachedFixtureURI = nullptr;
  const auto run = [](const std::string& name, int64_t laterHeight, const std::string& afterFirstDiscard,
                      const std::string& afterSecondDiscard) {
    NativeLifecycle fixture(name);
    fixture.contracts.emplace(fixture.target, std::make_unique<LifecycleUriFixture>(
      fixture.target, fixture.sender, fixture.options.getChainID()));
    auto call = [&](const std::string& signature, const std::string& argument,
                    int64_t height, ContractHost::Outcome outcome) {
      auto ctx = fixture.context(height);
      ContractHost host(nullptr, fixture.chain.storage(), Hash{}, ctx);
      Gas gas(1'000'000);
      auto input = lifecycleInput(signature);
      if (!argument.empty()) Utils::appendBytes(input, ABI::Encoder::encodeData(argument));
      host.stage(EncodedCallMessage(fixture.sender, fixture.target, gas, uint256_t(0), input));
      host.finalize(outcome);
    };

    call("createFixtureToken()", "", 10, ContractHost::Outcome::Success);
    call("setFixtureURI(string)", "uri:legacy", 10, ContractHost::Outcome::Success);
    DB db(fixture.path + "/alias-activation");
    REQUIRE(db.putBatch(fixture.contracts.at(fixture.target)->dump()));
    fixture.contracts.at(fixture.target) = std::make_unique<LifecycleUriFixture>(fixture.target, db);
    auto& loaded = dynamic_cast<LifecycleUriFixture&>(*fixture.contracts.at(fixture.target));
    REQUIRE(loaded.tokenURI(uint256_t(7)) == "uri:legacy");

    // at() hands out a persistent alias while the historical map is still at 10.
    call("cacheFixtureURI()", "", 10, ContractHost::Outcome::Success);
    // A later host writes only through that alias and fails.
    call("writeCachedFixtureURI(string)", "uri:first-discard", laterHeight, ContractHost::Outcome::Failure);
    CHECK(loaded.tokenURI(uint256_t(7)) == afterFirstDiscard);
    // The existing-key assignment keeps that alias valid.
    call("assignExistingFixtureURI(string)", "uri:activated", laterHeight, ContractHost::Outcome::Success);
    REQUIRE(loaded.tokenURI(uint256_t(7)) == "uri:activated");
    // A later host mutates only through the saved alias and fails.
    call("writeCachedFixtureURI(string)", "uri:discarded", laterHeight, ContractHost::Outcome::Failure);
    CHECK(loaded.tokenURI(uint256_t(7)) == afterSecondDiscard);
    REQUIRE(db.putBatch(loaded.dump()));
    CHECK(LifecycleUriFixture(fixture.target, db).tokenURI(uint256_t(7)) == afterSecondDiscard);
  };

  SECTION("height 10: later raw alias writes roll back (legacy promise)") {
    // Each host's root boundary enrolls the persistently aliased map and
    // captures its current values, so both failed alias-only writes are undone.
    run("uriAliasLegacy", 10, "uri:legacy", "uri:activated");
  }
  SECTION("height 11: a retained alias write is not rolled back") {
    // The height-11 host captures nothing at its root and the map is never
    // touched through its API, so the failed transactions keep the writes
    // and the dump persists the second one.
    run("uriAliasActivated", 11, "uri:first-discard", "uri:discarded");
  }
  cachedFixtureURI = nullptr;
}
