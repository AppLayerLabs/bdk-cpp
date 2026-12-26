#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/contracthost.h"
#include "contract/precompiledcontractexecutor.h"
#include "contract/precompiles/precompiles.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include <evmone/evmone.h>

#include "../sdktestsuite.hpp"

#include <algorithm>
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

template<class Row>
uint64_t storedExecutedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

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

Bytes callProgram(Byte opcode, Byte target, Byte gasHighByte = 0x03) {
  Bytes code{0x36, 0x5f, 0x5f, 0x37,  // Copy calldata.
             0x5f, 0x5f, 0x36, 0x5f}; // Return length and offset, input length and offset.
  if (opcode == 0xf1 || opcode == 0xf2) code.push_back(0x5f);
  const Bytes invoke{0x60, target, 0x62, gasHighByte, 0x00, 0x00, opcode,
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
  // EIP-2929: at height 11 the control's target 0x12 is an empty
  // account, cold on first access (2,600 instead of 100); MODEXP at 0x05 is a
  // precompile and always warm.
  constexpr uint64_t coldTarget = 2'500;
  CHECK(accepted.gasUsed + coldTarget == cheap.gasUsed + 500 + 3); // One word of returndata copy.
  CHECK(rejected.gasUsed + coldTarget == cheapInvalid.gasUsed + 0x30000); // All forwarded gas.

  HostFixture legacy(10);
  legacy.installCaller(callProgram(opcode, 5));
  const auto old = legacy.run(caller, ordinaryInput);
  REQUIRE(old.succeeded);
  if (opcode == 0xf4) {
    CHECK(old.output == successWord);
    CHECK(old.gasUsed + coldTarget == cheap.gasUsed);
  } else {
    CHECK(old.output == expected);
    const uint64_t legacyWrapper = opcode == 0xfa ? 0 : 1000;
    CHECK(old.gasUsed + coldTarget == cheap.gasUsed + legacyWrapper + 200 + 3);
  }
}

TEST_CASE("Osaka MODEXP enforces full-width header boundaries through every host route",
          "[osaka-modexp-host]") {
  const size_t axis = GENERATE(0, 1, 2);
  const size_t length = GENERATE(1023, 1024, 1025, 0x10000);
  const Byte opcode = GENERATE(0, 0xf1, 0xf2, 0xf4, 0xfa);
  CAPTURE(axis, length, opcode);
  Bytes header(96, 0);
  if (length == 0x10000) {
    header[32 * axis] = 0x80; // Set bit 255, independently of the low word.
  } else {
    header[32 * axis + 30] = uint8_t(length >> 8);
    header[32 * axis + 31] = uint8_t(length);
  }
  const bool admitted = length <= 1024;
  const size_t outputSize = admitted && axis == 2 ? length : 0;
  const uint64_t charge = axis == 1 ? (length == 1023 ? 253696 : 253952) : 32768;

  HostFixture active(11);
  if (opcode == 0) {
    const auto result = active.run(modexpAddress, header);
    CHECK(result.succeeded == admitted);
    CHECK(result.output == Bytes(outputSize, 0));
    CHECK(result.gasUsed == (admitted ? 21000 + charge : budget));
    if (admitted) {
      Gas tooLittle(charge - 1);
      CHECK_THROWS_AS(precompiles::modexpOsaka(header, tooLittle), OutOfGas);
      CHECK(uint64_t(tooLittle) == 0);
    }
    return;
  }

  // Both programs copy the same input. Only the return-data copy and expansion
  // after a successful child differ from a call to an empty account.
  HostFixture control(11);
  control.installCaller(callProgram(opcode, 0x12, 0x06));
  active.installCaller(callProgram(opcode, 5, 0x06));
  const auto baseline = control.run(caller, header);
  const auto result = active.run(caller, header);
  REQUIRE(baseline.succeeded);
  REQUIRE(result.succeeded);
  Bytes expected(32 + outputSize, 0);
  expected[31] = admitted;
  CHECK(result.output == expected);
  const uint64_t copiedWords = (outputSize + 31) / 32;
  const uint64_t wordsAfter = std::max<uint64_t>(3, copiedWords + 1);
  const uint64_t copyAndExpand = 3 * copiedWords + 3 * (wordsAfter - 3) + wordsAfter * wordsAfter / 512;
  // EIP-2929: the control's empty target 0x12 is cold at height 11
  // (+2,500); MODEXP at 0x05 is a warm precompile.
  CHECK(result.gasUsed + 2'500 == baseline.gasUsed + (admitted ? charge + copyAndExpand : 0x60000));
}

TEST_CASE("Both MODEXP profiles agree with pinned evmone output vectors",
          "[osaka-modexp-host]") {
  // evmone v0.24.0 (2a4decd), test/unittests/precompiles_expmod_test.cpp.
  constexpr struct {
    const char* base;
    const char* exponent;
    const char* modulus;
    const char* output;
  } vectors[] = {
    {"", "", "0200", "0001"},
    {"02", "03", "06", "02"},
    {"03", "03", "03a0", "001b"},
    {"03", "1c93", "61", "5f"},
  };
  for (const auto& vector : vectors) {
    CAPTURE(vector.base, vector.exponent, vector.modulus);
    const Bytes base = Hex::toBytes(vector.base);
    const Bytes exponent = Hex::toBytes(vector.exponent);
    const Bytes modulus = Hex::toBytes(vector.modulus);
    Bytes input(96, 0);
    input[31] = uint8_t(base.size());
    input[63] = uint8_t(exponent.size());
    input[95] = uint8_t(modulus.size());
    for (const auto* field : {&base, &exponent, &modulus}) {
      input.insert(input.end(), field->begin(), field->end());
    }
    const Bytes expected = Hex::toBytes(vector.output);
    Gas legacy(200);
    Gas active(500);
    CHECK(precompiles::modexp(input, legacy) == expected);
    CHECK(precompiles::modexpOsaka(input, active) == expected);
    CHECK(uint64_t(legacy) == 0);
    CHECK(uint64_t(active) == 0);
  }
}

TEST_CASE("An enclosing MODEXP call rolls back storage, value and durable logs on revert",
          "[osaka-modexp-host]") {
  auto program = callProgram(0xf1, 5);
  // Store 42 in slot 0 and emit LOG0 before the child call.
  program.insert(program.begin(), {0x60, 42, 0x5f, 0x55, 0x5f, 0x5f, 0xa0});
  Bytes input(96, 0);
  input[62] = 4;
  input[63] = 1;
  EventsDB::Filters filters;
  filters.address = caller;
  const auto logsBefore = offlineStorage().events().getEvents(filters, 10).size();

  HostFixture rolledBack(11);
  auto reverting = program;
  reverting.back() = 0xfd; // REVERT with the caught child result.
  rolledBack.installCaller(reverting);
  const auto failed = rolledBack.run(caller, input, 7);
  CHECK_FALSE(failed.succeeded);
  CHECK(failed.gasUsed < budget);
  CHECK(rolledBack.context.retrieve(caller, Hash{}) == Hash{});
  CHECK(rolledBack.context.getAccount(caller).getBalance() == 0);
  CHECK(rolledBack.context.getAccount(sender).getBalance() == 100);
  CHECK(offlineStorage().events().getEvents(filters, 10).size() == logsBefore);

  HostFixture admitted(11);
  admitted.installCaller(program);
  const auto simulated = admitted.run(caller, input, 7, true);
  REQUIRE(simulated.succeeded);
  CHECK(simulated.output == Bytes(32, 0));
  CHECK(admitted.context.retrieve(caller, Hash{}) == Hash{});
  CHECK(admitted.context.getAccount(caller).getBalance() == 0);
  CHECK(offlineStorage().events().getEvents(filters, 10).size() == logsBefore);
  const auto committed = admitted.run(caller, input, 7);
  REQUIRE(committed.succeeded);
  CHECK(committed.output == simulated.output);
  CHECK(committed.gasUsed == simulated.gasUsed);
  CHECK(admitted.context.retrieve(caller, Hash{}) == Hash(uint256_t(42)));
  CHECK(admitted.context.getAccount(caller).getBalance() == 7);
  CHECK(offlineStorage().events().getEvents(filters, 10).size() == logsBefore + 1);
}

TEST_CASE("MODEXP inclusion and snapshot replay agree across heights 10, 11 and 12",
          "[osaka-modexp-host]") {
  const auto root = SDKTestSuite::createTestDumpPath("osakaModexp");
  const auto replayRoot = SDKTestSuite::createTestDumpPath("osakaModexpReplay");
  const auto options = SDKTestSuite::getOptionsForTest(root);
  const auto replayOptions = SDKTestSuite::getOptionsForTest(replayRoot);
  Blockchain original(options, "modexp");
  Blockchain replay(replayOptions, "modexp-replay");
  const PrivKey key(Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000004"));
  const auto signer = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const PubKey validator = Secp256k1::toPub(PrivKey(
    Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000002")));
  const auto proposer = Comet::getCometAddressFromPubKey(validator.asBytes());
  const uint256_t initialBalance("1000000000000000000000");
  const uint256_t price = 2'500'000'000;
  constexpr uint64_t gasLimit = 100'000;
  constexpr uint64_t value = 7;
  original.state().initChain(9, 1'700'000'000, {{validator.asBytes(), 10}});
  original.state().setBalance(signer, initialBalance);
  original.state().saveSnapshot(root + "/height-9");
  replay.state().loadSnapshot(root + "/height-9", false);

  uint256_t signerBalance = initialBalance;
  uint256_t precompileBalance = 0;
  for (uint64_t height : {10, 11, 12}) {
    CAPTURE(height);
    auto input = modexpInput(1, 1, 1);
    if (height <= 11) {
      input = Bytes(96, 0);
      input[62] = 4;
      input[63] = 1; // A header-only 1025-byte exponent, with empty base and modulus.
    }
    const bool expectedSuccess = height != 11;
    // From height 11 the sender pays the declared limit.
    const uint64_t expectedGas = height == 10 ? 22'200 : gasLimit;
    // Height 12 uses 21'500 + 468 for the 99-byte calldata intrinsic, which is
    // below the EIP-7623 floor of 93 zero and 6 nonzero bytes:
    // 21'000 + 10 * 93 + 40 * 6.
    const uint64_t executedGas = height == 12 ? 22'170 : expectedGas;
    const uint64_t nonce = height - 10;
    const TxBlock signedTx(std::optional<Address>{modexpAddress}, signer, input, options.getChainID(),
                           nonce, value, 0, price, gasLimit, key, {});
    const auto tx = std::make_shared<TxBlock>(signedTx.rlpSerialize(), options.getChainID());
    const FinalizedBlock block(Address(proposer), height == 10 ? Hash{} : Hash(uint256_t(height - 1)),
      Hash{}, 1'700'000'000'000'000ULL + height, height, {tx}, Hash(uint256_t(height)), Hash{});
    signerBalance -= price * expectedGas;
    if (expectedSuccess) {
      signerBalance -= value;
      precompileBalance += value;
    }
    for (auto* node : {&original, &replay}) {
      std::vector<bool> succeeded;
      std::vector<uint64_t> gasUsed;
      std::vector<CometValidatorUpdate> updates;
      node->state().processBlock(block, succeeded, gasUsed, updates);
      CHECK(succeeded == std::vector<bool>{expectedSuccess});
      CHECK(gasUsed == std::vector<uint64_t>{expectedGas});
      const auto record = node->storage().getTxAdditionalData(tx->hash());
      REQUIRE(record.has_value());
      CHECK(record->succeeded == expectedSuccess);
      CHECK(record->gasUsed == expectedGas);
      CHECK(storedExecutedGas(*record) == executedGas);
      CHECK(node->state().getHeight() == height);
      CHECK(node->state().getNativeNonce(signer) == nonce + 1);
      CHECK(node->state().getNativeBalance(signer) == signerBalance);
      CHECK(node->state().getNativeBalance(modexpAddress) == precompileBalance);
    }
  }
  original.state().saveSnapshot(root + "/height-12");
  replay.state().saveSnapshot(replayRoot + "/height-12");
  const auto direct = DB(root + "/height-12").getBatch(Bytes{});
  const auto repeated = DB(replayRoot + "/height-12").getBatch(Bytes{});
  CHECK(std::equal(direct.begin(), direct.end(), repeated.begin(), repeated.end(),
    [](const auto& a, const auto& b) { return a.key == b.key && a.value == b.value; }));
}
