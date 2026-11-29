#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/templates/systemcontract.h"
#include "core/blockchain.h"
#include "utils/db.h"
#include "../sdktestsuite.hpp"

#include <cstdlib>
#include <evmone/evmone.h>
#include <map>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr uint64_t stakeUnit = 1'000'000'000;
const Address systemAddress = ProtocolContractAddresses.at("SystemContract");
const PubKey validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(34))));
const Address sender = Secp256k1::toAddress(validator);
const std::string validatorHex = Hex::fromBytes(validator.asBytes()).get();

using Rows = std::map<Bytes, Bytes>;

Storage& systemFixtureStorage() {
  static const auto path = SDKTestSuite::createTestDumpPath("systemOwnerStorage");
  static const auto options = SDKTestSuite::getOptionsForTest(path);
  static Blockchain chain(options, "system-owner-fixture");
  return chain.storage();
}

Bytes input(const std::string& signature, const Bytes& args = {}) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes result(hash.begin(), hash.begin() + 4);
  Utils::appendBytes(result, args);
  return result;
}

const Bytes stakeCall = input("stake()");
const Bytes slotCall = input("voteSlots(string,uint64)", ABI::Encoder::encodeData(validatorHex, uint64_t(2)));
const Bytes delegateCall = input("delegate(string,uint256)",
  ABI::Encoder::encodeData(validatorHex, uint256_t(3 * stakeUnit)));

Rows snapshot(const DB& db) {
  Rows result;
  for (const auto& row : db.getBatch(DBPrefix::contracts)) {
    result.emplace(row.key, row.value);
  }
  return result;
}

struct Fixture {
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;

  explicit Fixture(const DB* saved = nullptr) {
    REQUIRE(vm != nullptr);
    if (saved) {
      contracts.emplace(systemAddress, std::make_unique<SystemContract>(systemAddress, *saved));
    } else {
      contracts.emplace(systemAddress, std::make_unique<SystemContract>(
        std::vector<std::string>{validatorHex}, uint64_t(1), uint64_t(4),
        systemAddress, sender, uint64_t(1)));
    }
    auto context = execution(10);
    context.createAccount(sender).setBalance(uint256_t(100 * stakeUnit));
    context.createAccount(systemAddress).setContractType(ContractType::CPP);
    context.commit();
  }

  ExecutionContext execution(int64_t height) {
    return ExecutionContext::Builder()
      .accounts(accounts).storage(slots).storageOccupancy(occupancy).contracts(contracts)
      .evmContracts(evmContracts).blockNumber(height).blockTimestamp(0).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).blockGasLimit(1'000'000).build();
  }

  SystemContract& system() {
    return static_cast<SystemContract&>(*contracts.at(systemAddress));
  }

  void call(const Bytes& data, uint64_t amount, int64_t height, bool discard) {
    auto context = execution(height);
    ContractHost host(vm.get(), systemFixtureStorage(), Hash{}, context);
    Gas gas(500'000);
    EncodedCallMessage msg(sender, systemAddress, gas, uint256_t(amount), View<Bytes>(data));
    if (discard) {
      host.simulate(msg);
      host.finalize(ContractHost::Outcome::DiscardSimulation);
    } else {
      host.execute(msg);
    }
  }

  void save(const std::string& path) {
    DB db(path);
    db.putBatch(system().dump());
  }
};

void checkContinuation(const std::string& root) {
  DB seed(root + "/seed", DB::OpenMode::ReadOnly);
  Fixture fixture(&seed);
  fixture.call(stakeCall, 3 * stakeUnit, 11, true);
  fixture.call(slotCall, 0, 11, true);
  fixture.save(root + "/discarded");
  DB discarded(root + "/discarded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(discarded) == snapshot(seed));

  fixture.call(stakeCall, 2 * stakeUnit, 11, false);
  fixture.save(root + "/continued");
  DB continued(root + "/continued", DB::OpenMode::ReadOnly);
  Bytes stakePrefix = DBPrefix::contracts;
  Utils::appendBytes(stakePrefix, systemAddress.asBytes());
  Utils::appendBytes(stakePrefix, StrConv::stringToBytes("stakes_"));
  CHECK(continued.get(sender.asBytes(), stakePrefix) == Utils::makeBytes(UintConv::uint64ToBytes(9)));
}
}

TEST_CASE("SafeVariable registration requires an owner while local mutation remains supported",
          "[regression][system-owner]") {
  SafeBool local;
  CHECK_THROWS_AS(local.enableRegister(), std::logic_error);
  local = true;
  local.commit();
  CHECK(static_cast<bool>(local));
}

TEST_CASE("SystemContract journals new and restored state through its real host",
          "[regression][system-owner]") {
  const auto root = SDKTestSuite::createTestDumpPath("systemOwnerReplay");
  Fixture fixture;
  fixture.call(stakeCall, 7 * stakeUnit, 10, false);
  fixture.save(root + "/seed");
  fixture.call(stakeCall, 3 * stakeUnit, 11, true);
  fixture.call(slotCall, 0, 11, true);
  fixture.save(root + "/after");
  const DB seed(root + "/seed", DB::OpenMode::ReadOnly);
  const DB after(root + "/after", DB::OpenMode::ReadOnly);
  CHECK(snapshot(after) == snapshot(seed));

  std::vector<std::pair<PubKey, uint64_t>> updates;
  fixture.system().finishBlock(updates);
  CHECK(fixture.system().getNumSlots() == 1);
  CHECK(updates.empty());
  checkContinuation(root);
}

TEST_CASE("SystemContract finalizes an activated delegation outside the host and reloads its vote",
          "[regression][system-owner]") {
  const auto root = SDKTestSuite::createTestDumpPath("systemOwnerFinalizer");
  Fixture fixture;
  fixture.call(stakeCall, 7 * stakeUnit, 11, false);
  fixture.call(delegateCall, 0, 11, false);

  std::vector<std::pair<PubKey, uint64_t>> updates;
  {
    ContractGlobals::Scope block(Address{}, Hash{}, 11, 0);
    REQUIRE(ContractGlobals::getBlockHeight() == 11);
    fixture.system().finishBlock(updates);
  }
  REQUIRE(updates.size() == 1);
  CHECK(updates.front().first == validator);
  CHECK(updates.front().second == 3);

  fixture.save(root + "/finalized");
  DB finalized(root + "/finalized", DB::OpenMode::ReadOnly);
  Bytes votePrefix = DBPrefix::contracts;
  Utils::appendBytes(votePrefix, systemAddress.asBytes());
  Utils::appendBytes(votePrefix, StrConv::stringToBytes("validatorVotes_"));
  CHECK(finalized.get(UintConv::uint32ToBytes(0), votePrefix)
    == Utils::makeBytes(UintConv::uint64ToBytes(3)));

  Fixture restored(&finalized);
  restored.save(root + "/reloaded");
  DB reloaded(root + "/reloaded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(reloaded) == snapshot(finalized));
}

TEST_CASE("SystemContract journal survives replay in a fresh executable",
          "[regression][system-owner]") {
  const auto root = SDKTestSuite::createTestDumpPath("systemOwnerFresh");
  Fixture fixture;
  fixture.call(stakeCall, 7 * stakeUnit, 10, false);
  fixture.save(root + "/seed");
  REQUIRE(::setenv("BDK_SYSTEM_REPLAY", root.c_str(), 1) == 0);
  const pid_t child = ::fork();
  if (child == 0) {
    ::execl("/proc/self/exe", "bdkd-tests", "[system-owner-child]", static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int status = 0;
  const auto waited = child > 0 ? ::waitpid(child, &status, 0) : pid_t(-1);
  ::unsetenv("BDK_SYSTEM_REPLAY");
  REQUIRE(child > 0);
  REQUIRE(waited == child);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("SystemContract slot votes restore across create and loaded finalization",
          "[regression][system]") {
  const auto root = SDKTestSuite::createTestDumpPath("systemSlots");
  Fixture created;
  created.save(root + "/initial");
  const DB initial(root + "/initial", DB::OpenMode::ReadOnly);
  const auto baseline = snapshot(initial);
  REQUIRE(created.system().getNumSlots() == 1);

  created.call(slotCall, 0, 11, true);
  created.save(root + "/discarded");
  const DB discarded(root + "/discarded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(discarded) == baseline);

  created.call(slotCall, 0, 11, false);
  std::vector<std::pair<PubKey, uint64_t>> updates;
  {
    ContractGlobals::Scope block(Address{}, Hash{}, 11, 0);
    created.system().finishBlock(updates);
  }
  CHECK(created.system().getNumSlots() == 2);
  created.save(root + "/committed");
  const DB committed(root + "/committed", DB::OpenMode::ReadOnly);
  const auto committedRows = snapshot(committed);
  CHECK(committedRows != baseline);

  Fixture loaded(&committed);
  REQUIRE(loaded.system().getNumSlots() == 2);
  loaded.save(root + "/loaded");
  const DB loadedImage(root + "/loaded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(loadedImage) == committedRows);

  const auto lowerVote = input("voteSlots(string,uint64)", ABI::Encoder::encodeData(validatorHex, uint64_t(1)));
  loaded.call(lowerVote, 0, 12, true);
  loaded.save(root + "/loaded-discarded");
  const DB loadedDiscarded(root + "/loaded-discarded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(loadedDiscarded) == committedRows);

  loaded.call(lowerVote, 0, 12, false);
  updates.clear();
  {
    ContractGlobals::Scope block(Address{}, Hash{}, 12, 0);
    loaded.system().finishBlock(updates);
  }
  CHECK(loaded.system().getNumSlots() == 1);
  loaded.save(root + "/lowered");
  const DB lowered(root + "/lowered", DB::OpenMode::ReadOnly);
  Fixture reloaded(&lowered);
  CHECK(reloaded.system().getNumSlots() == 1);
  reloaded.save(root + "/reloaded");
  const DB reloadedImage(root + "/reloaded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(reloadedImage) == snapshot(lowered));
}

TEST_CASE("SystemContract direct slot and stake rows survive discard commit and loaded finalization",
          "[regression][fields]") {
  const auto root = SDKTestSuite::createTestDumpPath("systemDirectFields");
  Bytes contractPrefix = DBPrefix::contracts;
  Utils::appendBytes(contractPrefix, systemAddress.asBytes());
  Bytes stakesPrefix = contractPrefix;
  Utils::appendBytes(stakesPrefix, StrConv::stringToBytes("stakes_"));
  const auto fieldValue = [&](const DB& db, const std::string& field) {
    return db.get(field, contractPrefix);
  };
  const auto expected = [](uint64_t value) {
    return Utils::makeBytes(UintConv::uint64ToBytes(value));
  };

  Fixture created;
  created.save(root + "/created");
  const DB initial(root + "/created", DB::OpenMode::ReadOnly);
  const Rows initialRows = snapshot(initial);
  CHECK(fieldValue(initial, "numSlots_") == expected(1));
  CHECK(fieldValue(initial, "maxSlots_") == expected(4));

  created.call(stakeCall, 7 * stakeUnit, 11, true);
  created.save(root + "/created-discarded");
  const DB discarded(root + "/created-discarded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(discarded) == initialRows);

  created.call(stakeCall, 7 * stakeUnit, 11, false);
  created.save(root + "/committed");
  const DB committed(root + "/committed", DB::OpenMode::ReadOnly);
  CHECK(fieldValue(committed, "numSlots_") == expected(1));
  CHECK(fieldValue(committed, "maxSlots_") == expected(4));
  CHECK(committed.get(sender.asBytes(), stakesPrefix) == expected(7));

  Fixture loaded(&committed);
  loaded.save(root + "/loaded");
  const DB loadedImage(root + "/loaded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(loadedImage) == snapshot(committed));
  loaded.call(stakeCall, 3 * stakeUnit, 12, true);
  loaded.save(root + "/loaded-discarded");
  const DB loadedDiscarded(root + "/loaded-discarded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(loadedDiscarded) == snapshot(committed));

  loaded.call(stakeCall, 2 * stakeUnit, 12, false);
  std::vector<std::pair<PubKey, uint64_t>> updates;
  {
    ContractGlobals::Scope block(Address{}, Hash{}, 12, 0);
    loaded.system().finishBlock(updates);
  }
  loaded.save(root + "/finalized");
  const DB finalized(root + "/finalized", DB::OpenMode::ReadOnly);
  CHECK(fieldValue(finalized, "numSlots_") == expected(1));
  CHECK(fieldValue(finalized, "maxSlots_") == expected(4));
  CHECK(finalized.get(sender.asBytes(), stakesPrefix) == expected(9));
  Fixture reloaded(&finalized);
  reloaded.save(root + "/reloaded");
  const DB reloadedImage(root + "/reloaded", DB::OpenMode::ReadOnly);
  CHECK(snapshot(reloadedImage) == snapshot(finalized));
}

TEST_CASE("Fresh SystemContract journal replay child", "[.][system-owner-child]") {
  const auto* path = std::getenv("BDK_SYSTEM_REPLAY");
  REQUIRE(path != nullptr);
  checkContinuation(path);
}
