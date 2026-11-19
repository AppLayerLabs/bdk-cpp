#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/contracthost.h"
#include "core/blockchain.h"
#include <evmone/evmone.h>

#include "../sdktestsuite.hpp"

#include <filesystem>
#include <memory>

namespace {
const Address sender = bytes::hex("0x1234000000000000000000000000000000000000");
const Address caller = bytes::hex("0x2345000000000000000000000000000000000000");
constexpr uint64_t gasLimit = 1'000'000;
constexpr uint64_t intrinsic = 21'000;

Address addressAt(uint16_t index) {
  BytesArr<20> bytes{};
  bytes[18] = uint8_t(index >> 8);
  bytes[19] = uint8_t(index);
  return Address(bytes);
}

Storage& offlineStorage() {
  static const std::string path = Utils::getTestDumpPath() + "/osakaPrecompileRegistry";
  std::filesystem::create_directories(path);
  static Options options = SDKTestSuite::getOptionsForTest(
    path, false, "", 26656, 26657, 0, 1, {}, 0, 1000, "1s", "0s", 8545);
  static Blockchain chain(options, "osaka-precompile-registry");
  return chain.storage();
}

struct Result {
  bool ok;
  Bytes output;
  uint64_t gasUsed;
};

struct Fixture {
  explicit Fixture(int64_t height)
    : context(ExecutionContext::Builder()
        .accounts(accounts).storage(slots).storageOccupancy(occupancy).contracts(contracts)
        .evmContracts(evmContracts).blockGasLimit(gasLimit).blockNumber(height)
        .blockTimestamp(0).txIndex(0).blockCoinbase(Address{}).txOrigin(sender)
        .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build()) {
    REQUIRE(vm);
    context.createAccount(sender).setBalance(uint256_t(100));
    context.commit();
  }

  void deploy(const Bytes& code, uint256_t balance = 0) {
    const auto hash = Utils::sha3(code);
    auto account = context.createAccount(caller);
    account.setBalance(balance);
    account.setCode(context.checkEVMContract(hash, code), hash);
    account.setContractType(ContractType::EVM);
    context.commit();
  }

  Result call(const Address& target, const Bytes& input = {}, uint64_t amount = 0,
              uint64_t budget = gasLimit, bool simulate = false) {
    Gas gas(budget);
    EncodedCallMessage msg(sender, target, gas, uint256_t(amount), View<Bytes>(input));
    ContractHost host(vm.get(), offlineStorage(), Hash{}, context);
    try {
      auto output = simulate ? host.simulate(msg) : host.execute(msg);
      return {true, std::move(output), budget - uint64_t(gas)};
    } catch (const std::exception&) {
      return {false, {}, budget - uint64_t(gas)};
    }
  }

  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  ExecutionContext context;
};
}

TEST_CASE("Osaka standard precompile registration and charges start at height eleven",
          "[osaka-precompile-registry]") {
  struct Vector { uint16_t address; Bytes input; Bytes output; uint64_t gas; };
  Bytes trueWord(32, 0);
  trueWord.back() = 1;
  const std::vector<Vector> vectors{
    {1, {}, {}, 3000},
    {2, {}, Utils::makeBytes(bytes::hex("0xe3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")), 60},
    {3, {}, Utils::makeBytes(bytes::hex("0x0000000000000000000000009c1185a5c5e9fc54612808977ee8f548b2258d31")), 600},
    {4, {0x12, 0x34}, {0x12, 0x34}, 18},
    {6, {}, Bytes(64, 0), 150},
    {7, {}, Bytes(64, 0), 6000},
    {8, {}, trueWord, 45000},
    {11, Bytes(256, 0), Bytes(128, 0), 375},
    {12, Bytes(160, 0), Bytes(128, 0), 12000},
    {13, Bytes(512, 0), Bytes(256, 0), 600},
    {14, Bytes(288, 0), Bytes(256, 0), 22500},
    {15, Bytes(384, 0), trueWord, 70300},
    {0x100, Bytes(160, 0), {}, 6900},
  };
  Fixture legacy(10);
  Fixture active(11);
  for (const auto& vector : vectors) {
    CAPTURE(vector.address);
    const auto newResult = active.call(addressAt(vector.address), vector.input);
    CHECK(newResult.ok);
    CHECK(newResult.gasUsed == intrinsic + vector.gas);
    CHECK(newResult.output == vector.output);

    const auto oldResult = legacy.call(addressAt(vector.address), vector.input);
    CHECK(oldResult.ok);
    if (vector.address <= 4) {
      CHECK(oldResult.gasUsed == intrinsic + 1000 + vector.gas);
      CHECK(oldResult.output == vector.output);
    } else {
      CHECK(oldResult.gasUsed == intrinsic);
      CHECK(oldResult.output.empty());
    }
  }
  for (const auto address : {0, 0x12, 0x101}) {
    const auto result = active.call(addressAt(address), {0x12});
    CHECK(result.ok);
    CHECK(result.gasUsed == intrinsic);
    CHECK(result.output.empty());
  }
  const auto simulated = active.call(addressAt(4), {0x42}, 0, gasLimit, true);
  CHECK(simulated.output == Bytes{0x42});
  CHECK(simulated.gasUsed == intrinsic + 18);
}

TEST_CASE("Osaka activation selects CLZ in the pinned VM",
          "[osaka-precompile-registry]") {
  const Bytes code{0x5f, 0x1e, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
  Fixture legacy(10);
  legacy.deploy(code);
  CHECK_FALSE(legacy.call(caller).ok);
  Fixture active(11);
  active.deploy(code);
  const auto result = active.call(caller);
  Bytes expected(32, 0);
  expected[30] = 1;
  CHECK(result.ok);
  CHECK(result.output == expected);
  CHECK(result.gasUsed == intrinsic + 20);
}

TEST_CASE("Osaka exceptional precompile failure rolls back call value",
          "[osaka-precompile-registry]") {
  Fixture active(11);
  for (const auto address : {9, 10, 11, 12, 13, 14, 15, 16, 17}) {
    CAPTURE(address);
    const Address target = addressAt(address);
    const auto rejected = active.call(target, {}, 7);
    CHECK_FALSE(rejected.ok);
    CHECK(rejected.gasUsed == gasLimit);
    CHECK(active.context.getAccount(sender).getBalance() == uint256_t(100));
    CHECK_FALSE(active.context.accountExists(target));
    CHECK(active.context.getEvents().empty());
  }
}
