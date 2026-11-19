#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/contracthost.h"
#include "core/blockchain.h"
#include <evmone/evmone.h>

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string_view>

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
  const auto simulated = active.call(addressAt(4), {0x42}, 7, gasLimit, true);
  CHECK(simulated.output == Bytes{0x42});
  CHECK(simulated.gasUsed == intrinsic + 18);
  CHECK(active.context.getAccount(sender).getBalance() == uint256_t(100));
  CHECK_FALSE(active.context.accountExists(addressAt(4)));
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

TEST_CASE("Osaka precompiles return standard Blake2, KZG, BLS map and P-256 results",
          "[osaka-precompile-vectors]") {
  const auto decode = [](std::string_view encoded) { return Utils::makeBytes(bytes::hex(encoded)); };
  Fixture active(11);
  const auto blake = active.call(addressAt(9), Bytes(213, 0));
  CHECK(blake.ok);
  CHECK(blake.gasUsed == intrinsic);
  CHECK(blake.output == decode(
    "0x08c9bcf367e6096a3ba7ca8485ae67bb2bf894fe72f36e3cf1361d5f3af54fa5"
    "d182e6ad7f520e511f6c3e2b8c68059b6bbd41fbabd9831f79217e1319cde05b"));

  // The zero polynomial has both commitment and proof encoded as infinity.
  Bytes kzgInput(192, 0);
  const auto versionedHash = decode("0x010657f37554c781402a22917dee2f75def7ab966d7b770905398eba3c444014");
  std::copy(versionedHash.begin(), versionedHash.end(), kzgInput.begin());
  kzgInput[96] = 0xc0;
  kzgInput[144] = 0xc0;
  const auto kzg = active.call(addressAt(10), kzgInput);
  CHECK(kzg.ok);
  CHECK(kzg.gasUsed == intrinsic + 50'000);
  CHECK(kzg.output == decode(
    "0x0000000000000000000000000000000000000000000000000000000000001000"
    "73eda753299d7d483339d80809a1d80553bda402fffe5bfeffffffff00000001"));

  // P-256 with public key G, digest zero, and the signature r = s = G.x.
  const auto p256Input = decode(
    "0x0000000000000000000000000000000000000000000000000000000000000000"
    "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296"
    "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296"
    "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296"
    "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5");
  const auto p256 = active.call(addressAt(0x100), p256Input);
  CHECK(p256.ok);
  CHECK(p256.gasUsed == intrinsic + 6900);
  Bytes trueWord(32, 0);
  trueWord.back() = 1;
  CHECK(p256.output == trueWord);

  // Known EIP-2537 map vectors retained by the pinned evmone test suite.
  const auto result16 = active.call(addressAt(16), decode(
    "0x00000000000000000000000000000000156c8a6a2c184569d69a76be144b5c"
    "dc5141d2d2ca4fe341f011e25e3969c55ad9e9b9ce2eb833c81a908e5fa4ac5f"
    "03"));
  CHECK(result16.ok);
  CHECK(result16.gasUsed == intrinsic + 5500);
  CHECK(result16.output == decode(
    "0x00000000000000000000000000000000184bb665c37ff561a89ec2122dd343"
    "f20e0f4cbcaec84e3c3052ea81d1834e192c426074b02ed3dca4e7676ce4ce48"
    "ba0000000000000000000000000000000004407b8d35af4dacc809927071fc04"
    "05218f1401a6d15af775810e4e460064bcc9468beeba82fdc751be70476c888b"
    "f3"));
  const auto result17 = active.call(addressAt(17), decode(
    "0x0000000000000000000000000000000007355d25caf6e7f2f0cb2812ca0e51"
    "3bd026ed09dda65b177500fa31714e09ea0ded3a078b526bed3307f804d4b93b"
    "040000000000000000000000000000000002829ce3c021339ccb5caf3e187f63"
    "70e1e2a311dec9b75363117063ab2015603ff52c3d3b98f19c2f65575e99e8b7"
    "8c"));
  CHECK(result17.ok);
  CHECK(result17.gasUsed == intrinsic + 23'800);
  CHECK(result17.output == decode(
    "0x0000000000000000000000000000000000e7f4568a82b4b7dc1f14c6aaa055"
    "edf51502319c723c4dc2688c7fe5944c213f510328082396515734b6612c4e7b"
    "b700000000000000000000000000000000126b855e9e69b1f691f816e48ac697"
    "7664d24d99f8724868a184186469ddfd4617367e94527d4b74fc86413483afb3"
    "5b000000000000000000000000000000000caead0fd7b6176c01436833c79d30"
    "5c78be307da5f6af6c133c47311def6ff1e0babf57a0fb5539fce7ee12407b0a"
    "42000000000000000000000000000000001498aadcf7ae2b345243e281ae076d"
    "f6de84455d766ab6fcdaad71fab60abb2e8b980a440043cd305db09d283c895e"
    "3d"));

  Fixture legacy(10);
  const auto legacyBlake = legacy.call(addressAt(9), Bytes(213, 0));
  CHECK(legacyBlake.ok);
  CHECK(legacyBlake.output == blake.output);
  CHECK(legacyBlake.gasUsed == intrinsic + 1000);
  for (const auto address : {10, 16, 17, 0x100}) {
    const auto absent = legacy.call(addressAt(address), {0x42});
    CHECK(absent.ok);
    CHECK(absent.gasUsed == intrinsic);
    CHECK(absent.output.empty());
  }
}

TEST_CASE("Osaka nested call kinds select the actual precompile code address",
          "[osaka-precompile-vectors]") {
  const auto opcode = GENERATE(0xf1, 0xf2, 0xf4, 0xfa); // CALL, CALLCODE, DELEGATECALL, STATICCALL.
  CAPTURE(opcode);
  const auto program = [](int op, Byte target) {
    Bytes code{0x36, 0x5f, 0x5f, 0x37,  // Copy calldata to offset zero.
               0x5f, 0x5f, 0x36, 0x5f}; // Out length and offset, in length and offset.
    if (op == 0xf1 || op == 0xf2) code.push_back(0x5f); // Zero explicit value.
    const Bytes callAndReturn{0x60, target, 0x62, 0x03, 0x00, 0x00, Byte(op),
      0x5f, 0x52,                         // Store call success as the first word.
      0x3d, 0x5f, 0x60, 0x20, 0x3e,       // Append child returndata.
      0x3d, 0x60, 0x20, 0x01, 0x5f, 0xf3};
    code.insert(code.end(), callAndReturn.begin(), callAndReturn.end());
    return code;
  };
  Fixture active(11);
  active.deploy(program(opcode, 11));
  auto valid = active.call(caller, Bytes(256, 0));
  REQUIRE(valid.ok);
  Bytes expected(32 + 128, 0);
  expected[31] = 1;
  CHECK(valid.output == expected);

  auto rejected = active.call(caller, {});
  REQUIRE(rejected.ok);
  CHECK(rejected.output == Bytes(32, 0));

  Fixture legacy(10);
  legacy.deploy(program(opcode, 11));
  const auto absent = legacy.call(caller, Bytes(256, 0));
  REQUIRE(absent.ok);
  expected.resize(32);
  CHECK(absent.output == expected);
}
