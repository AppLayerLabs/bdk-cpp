#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/contracthost.h"
#include "contract/precompiledcontractexecutor.h"
#include "contract/precompiles/precompiles.h"
#include "core/blockchain.h"
#include <evmone/evmone.h>

#include "../sdktestsuite.hpp"

#include <filesystem>
#include <memory>

namespace {
const Address modexpAddress = bytes::hex("0x0000000000000000000000000000000000000005");
const Address sender = bytes::hex("0xeeee000000000000000000000000000000000001");
const Address caller = bytes::hex("0xeeee000000000000000000000000000000000002");
constexpr uint64_t budget = 1'000'000;

Bytes modexpInput(uint16_t base, uint16_t exponent, uint16_t modulus) {
  Bytes input(96 + size_t(base) + exponent + modulus, 0);
  const auto sizeAt = [&](size_t word, uint16_t bytes) {
    input[word * 32 + 30] = uint8_t(bytes >> 8);
    input[word * 32 + 31] = uint8_t(bytes);
  };
  sizeAt(0, base);
  sizeAt(1, exponent);
  sizeAt(2, modulus);
  if (base) input[96 + base - 1] = 2;
  if (exponent) input[96 + base + exponent - 1] = exponent == 1 ? 16 : 1;
  if (modulus) input.back() = 17;
  return input;
}

Storage& offlineStorage() {
  static const auto path = Utils::getTestDumpPath() + "/osakaModexpHost";
  std::filesystem::create_directories(path);
  static Options options = SDKTestSuite::getOptionsForTest(
    path, false, "", 26656, 26657, 0, 1, {}, 0, 1000, "1s", "0s", 8545);
  static Blockchain chain(options, "osaka-modexp-host");
  return chain.storage();
}

struct HostResult { bool succeeded; Bytes output; uint64_t gasUsed; };

struct HostFixture {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts native;
  ExecutionContext::EVMContracts contracts;
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext context;

  explicit HostFixture(int64_t number)
    : context(ExecutionContext::Builder().accounts(accounts).storage(slots)
        .storageOccupancy(occupancy).contracts(native).evmContracts(contracts)
        .blockGasLimit(budget).blockNumber(number).blockTimestamp(0).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
        .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build()) {
    REQUIRE(vm);
    context.createAccount(sender).setBalance(uint256_t(100));
    context.commit();
  }

  void installCaller(const Bytes& code) {
    const auto hash = Utils::sha3(code);
    auto account = context.createAccount(caller);
    account.setCode(context.checkEVMContract(hash, code), hash);
    account.setContractType(ContractType::EVM);
    context.commit();
  }

  HostResult run(const Address& target, const Bytes& input, uint64_t value = 0, bool simulate = false) {
    Gas gas(budget);
    EncodedCallMessage msg(sender, target, gas, uint256_t(value), View<Bytes>(input));
    ContractHost host(vm.get(), offlineStorage(), Hash{}, context);
    try {
      auto output = simulate ? host.simulate(msg) : host.execute(msg);
      return {true, std::move(output), budget - uint64_t(gas)};
    } catch (const std::exception&) {
      return {false, {}, budget - uint64_t(gas)};
    }
  }
};

Bytes callProgram(Byte opcode, Byte target) {
  Bytes code{0x36, 0x5f, 0x5f, 0x37,  // Copy calldata.
             0x5f, 0x5f, 0x36, 0x5f}; // Return length and offset, input length and offset.
  if (opcode == 0xf1 || opcode == 0xf2) code.push_back(0x5f);
  const Bytes invoke{0x60, target, 0x62, 0x03, 0x00, 0x00, opcode,
    0x5f, 0x52, 0x3d, 0x5f, 0x60, 0x20, 0x3e,
    0x3d, 0x60, 0x20, 0x01, 0x5f, 0xf3};
  code.insert(code.end(), invoke.begin(), invoke.end());
  return code;
}
}

TEST_CASE("Osaka MODEXP checks each operand at 1023, 1024 and 1025 bytes",
          "[osaka-modexp-profile]") {
  const int axis = GENERATE(0, 1, 2);
  const uint16_t length = GENERATE(1023, 1024, 1025);
  CAPTURE(axis, length);
  const uint16_t modulus = axis == 2 ? length : 1;
  const auto input = modexpInput(axis == 0 ? length : 1, axis == 1 ? length : 1, modulus);
  Bytes expected(modulus, 0);
  expected.back() = axis == 1 ? 2 : 1;

  Gas historical(budget);
  CHECK(precompiles::modexp(input, historical) == expected);
  const uint64_t oldCharge = axis == 1
    ? (length == 1023 ? 2642 : length == 1024 ? 2645 : 2648)
    : (length == 1025 ? 22188 : 21845);
  CHECK(uint64_t(historical) == budget - oldCharge);

  Gas active(budget);
  if (length == 1025) {
    CHECK_THROWS_AS(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, active), PrecompileFailure);
    CHECK(uint64_t(active) == 0);
  } else {
    CHECK(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, active) == expected);
    const uint64_t charge = axis == 1 ? (length == 1023 ? 253696 : 253952) : 131072;
    CHECK(uint64_t(active) == budget - charge);
  }
}

TEST_CASE("Osaka MODEXP prices cheap inputs and full-width headers",
          "[osaka-modexp-profile]") {
  Gas empty(500);
  CHECK(PrecompiledContractExecutor::executeOsaka(modexpAddress, {}, empty).empty());
  CHECK(uint64_t(empty) == 0);

  Gas insufficient(499);
  CHECK_THROWS_AS(PrecompiledContractExecutor::executeOsaka(modexpAddress, {}, insufficient), OutOfGas);
  CHECK(uint64_t(insufficient) == 0);

  const auto cheapLegacy = modexpInput(0, 1025, 0);
  Gas legacy(200);
  CHECK(precompiles::modexp(cheapLegacy, legacy).empty());
  CHECK(uint64_t(legacy) == 0);

  for (const auto& input : {Bytes{0x80}, cheapLegacy}) {
    Gas gas(budget);
    CHECK_THROWS_AS(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, gas), PrecompileFailure);
    CHECK(uint64_t(gas) == 0);
  }
}

TEST_CASE("Osaka MODEXP doubles the exponent tail and transitions at 32 operand bytes",
          "[osaka-modexp-profile]") {
  for (const uint16_t base : {32, 33}) {
    CAPTURE(base);
    auto input = modexpInput(base, 33, 1);
    input[96 + base] = 1; // 248 head-bit shifts and one length-tail byte.
    input.back() = 1;
    Gas gas(budget);
    CHECK(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, gas) == Bytes{0});
    CHECK(uint64_t(gas) == budget - (base == 32 ? 4224 : 13200));
  }
}

TEST_CASE("MODEXP root execution and simulation cross the height-ten boundary",
          "[osaka-modexp-host]") {
  const auto input = modexpInput(1, 1, 1);
  HostFixture legacy(10);
  const auto old = legacy.run(modexpAddress, input);
  REQUIRE(old.succeeded);
  CHECK(old.output == Bytes{1});
  CHECK(old.gasUsed == 22'200);

  HostFixture active(11);
  const auto simulated = active.run(modexpAddress, input, 7, true);
  REQUIRE(simulated.succeeded);
  CHECK(simulated.output == Bytes{1});
  CHECK(simulated.gasUsed == 21'500);
  CHECK(active.context.getAccount(sender).getBalance() == uint256_t(100));
  CHECK_FALSE(active.context.accountExists(modexpAddress));
  CHECK(active.context.getEvents().empty());

  const auto rejected = active.run(modexpAddress, modexpInput(0, 1025, 0), 7);
  CHECK_FALSE(rejected.succeeded);
  CHECK(rejected.gasUsed == budget);
  CHECK(active.context.getAccount(sender).getBalance() == uint256_t(100));
  CHECK_FALSE(active.context.accountExists(modexpAddress));
  CHECK(active.context.getEvents().empty());

  const auto included = active.run(modexpAddress, input, 7);
  REQUIRE(included.succeeded);
  CHECK(included.output == Bytes{1});
  CHECK(included.gasUsed == 21'500);
  CHECK(active.context.getAccount(sender).getBalance() == uint256_t(93));
  CHECK(active.context.getAccount(modexpAddress).getBalance() == uint256_t(7));
}

TEST_CASE("Nested Osaka MODEXP uses standard child gas and exceptional halt",
          "[osaka-modexp-host]") {
  const Byte opcode = GENERATE(0xf1, 0xf2, 0xf4, 0xfa);
  CAPTURE(opcode);
  const auto ordinaryInput = modexpInput(1, 1, 1);
  Bytes invalidHeader(96, 0);
  invalidHeader[62] = 4;
  invalidHeader[63] = 1; // A declared exponent of 1025 with no payload.

  HostFixture active(11);
  active.installCaller(callProgram(opcode, 5));
  const auto accepted = active.run(caller, ordinaryInput);
  const auto rejected = active.run(caller, invalidHeader);
  REQUIRE(accepted.succeeded);
  REQUIRE(rejected.succeeded);
  Bytes expected(33, 0);
  expected[31] = 1;
  expected[32] = 1;
  CHECK(accepted.output == expected);
  CHECK(rejected.output == Bytes(32, 0));

  HostFixture control(11);
  control.installCaller(callProgram(opcode, 0x12));
  const auto cheap = control.run(caller, ordinaryInput);
  const auto cheapInvalid = control.run(caller, invalidHeader);
  REQUIRE(cheap.succeeded);
  REQUIRE(cheapInvalid.succeeded);
  Bytes successWord(32, 0);
  successWord.back() = 1;
  CHECK(cheap.output == successWord);
  CHECK(cheapInvalid.output == successWord);
  CHECK(accepted.gasUsed == cheap.gasUsed + 500 + 3); // One word of returndata copy.
  CHECK(rejected.gasUsed == cheapInvalid.gasUsed + 0x30000); // All forwarded gas.

  HostFixture legacy(10);
  legacy.installCaller(callProgram(opcode, 5));
  const auto old = legacy.run(caller, ordinaryInput);
  REQUIRE(old.succeeded);
  if (opcode == 0xf4) {
    CHECK(old.output == successWord);
    CHECK(old.gasUsed == cheap.gasUsed);
  } else {
    CHECK(old.output == expected);
    const uint64_t legacyWrapper = opcode == 0xfa ? 0 : 1000;
    CHECK(old.gasUsed == cheap.gasUsed + legacyWrapper + 200 + 3);
  }
}
