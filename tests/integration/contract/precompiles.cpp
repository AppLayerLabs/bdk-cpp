/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/precompiles/precompiles.h"
#include "contract/abi.h"
#include "contract/contracthost.h"
#include "evmone/evmone.h"

#include "bytes/hex.h"
#include "utils/ecdsa.h"
#include "utils/uintconv.h"

#include "../../sdktestsuite.hpp"

namespace TPRECOMPILES {
  struct EcRecoverCaller {
    Address callEcRecover(const Hash&, const uint8_t&, const Hash&, const Hash&) const { return Address{}; }

    static void registerContract() {
      ContractReflectionInterface::registerContractMethods<EcRecoverCaller>(
        std::vector<std::string>{},
        std::make_tuple("callEcRecover", &EcRecoverCaller::callEcRecover, FunctionTypes::View, std::vector<std::string>{"hash", "v", "r", "s"})
      );
    }
  };

  TEST_CASE("Precompiles", "[integration][contract][precompiles]") {
    SECTION("valid ecrecover") {
      const Hash hash = bytes::hex("0x456e9aea5e197a1f1af7a3e85a3212fa4049a3ba34c2289b4c860fc0b0c64ef3");
      const uint8_t v = 28;
      const Hash r = bytes::hex("0x9242685bf161793cc25603c231bc2f568eb630ea16aa137d2664ac8038825608");
      const Hash s = bytes::hex("0x4f8ae3bd7535248d0bd448298cc2e2071e56992d0774dc340c368ae950852ada");

      const Address expectedResult = bytes::hex("0x7156526fbd7a3c72969b54f64e42c10fbb768c8a");
      REQUIRE(precompiles::ecrecover(hash, v, r, s) == expectedResult);
    }

    SECTION("contract call for ecrecover") {
      const Bytes bytecode = Utils::makeBytes(bytes::hex("0x608060405234801561000f575f80fd5b5061035f8061001d5f395ff3fe608060405234801561000f575f80fd5b5060043610610029575f3560e01c8063265dc68c1461002d575b5f80fd5b61004760048036038101906100429190610194565b61005d565b6040516100549190610237565b60405180910390f35b5f806001868686866040515f8152602001604052604051610081949392919061026e565b6020604051602081039080840390855afa1580156100a1573d5f803e3d5ffd5b5050506020604051035190505f73ffffffffffffffffffffffffffffffffffffffff168173ffffffffffffffffffffffffffffffffffffffff160361011b576040517f08c379a00000000000000000000000000000000000000000000000000000000081526004016101129061030b565b60405180910390fd5b80915050949350505050565b5f80fd5b5f819050919050565b61013d8161012b565b8114610147575f80fd5b50565b5f8135905061015881610134565b92915050565b5f60ff82169050919050565b6101738161015e565b811461017d575f80fd5b50565b5f8135905061018e8161016a565b92915050565b5f805f80608085870312156101ac576101ab610127565b5b5f6101b98782880161014a565b94505060206101ca87828801610180565b93505060406101db8782880161014a565b92505060606101ec8782880161014a565b91505092959194509250565b5f73ffffffffffffffffffffffffffffffffffffffff82169050919050565b5f610221826101f8565b9050919050565b61023181610217565b82525050565b5f60208201905061024a5f830184610228565b92915050565b6102598161012b565b82525050565b6102688161015e565b82525050565b5f6080820190506102815f830187610250565b61028e602083018661025f565b61029b6040830185610250565b6102a86060830184610250565b95945050505050565b5f82825260208201905092915050565b7f696e76616c6964207369676e61747572650000000000000000000000000000005f82015250565b5f6102f56011836102b1565b9150610300826102c1565b602082019050919050565b5f6020820190508181035f830152610322816102e9565b905091905056fea26469706673582212200c75aacb55079af649692b63d700a6647842c0bd30bfef639e59862b2acbbed564736f6c63430008140033"));

      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("TestEcRecoverCall");
      const Address contract = sdk.deployBytecode(bytecode);

      const Hash hash = bytes::hex("0x456e9aea5e197a1f1af7a3e85a3212fa4049a3ba34c2289b4c860fc0b0c64ef3");
      const uint8_t v = 28;
      const Hash r = bytes::hex("0x9242685bf161793cc25603c231bc2f568eb630ea16aa137d2664ac8038825608");
      const Hash s = bytes::hex("0x4f8ae3bd7535248d0bd448298cc2e2071e56992d0774dc340c368ae950852ada");

      const Address expectedResult = bytes::hex("0x7156526fbd7a3c72969b54f64e42c10fbb768c8a");

      Address result = sdk.callViewFunction(contract, &EcRecoverCaller::callEcRecover, hash, v, r, s);

      REQUIRE(result == expectedResult);
    }
  }
}

namespace TPrecompileZeroRouting {
  constexpr Address sender = bytes::hex("0x00dead00665771855a34155f5e7405489df2c3c6");
  constexpr Address zero{};
  // 0x06 is currently outside the implemented registry. This is a control for
  // this narrow routing fix, not an assertion about a future fork profile.
  constexpr Address adjacent = bytes::hex("0x0000000000000000000000000000000000000006");
  constexpr Address caller = bytes::hex("0x0000000000000000000000000000000000001234");
  constexpr Address randomness = bytes::hex("0x1000000000000000000000000000100000000001");

  struct Result {
    bool succeeded = false;
    Bytes output;
    uint64_t gasLeft = 0;
    uint256_t senderBalance = 0;
    uint256_t targetBalance = 0;
    uint256_t callerBalance = 0;
    uint64_t senderNonce = 0;
    size_t events = 0;
  };

  Bytes nestedCode(bool isStatic, Byte target, Byte value, bool input) {
    Bytes code;
    if (input) {
      code.insert(code.end(), {0x60, 0xa5, 0x60, 0x00, 0x53}); // MSTORE8(0, 0xa5)
    }
    // The callee returns the CALL/STATICCALL success bit as a 32-byte word.
    code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0x60, Byte(input), 0x60, 0x00});
    if (!isStatic) code.insert(code.end(), {0x60, value});
    code.insert(code.end(), {0x60, target, 0x61, 0xff, 0xff, Byte(isStatic ? 0xfa : 0xf1),
                             0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3});
    return code;
  }

  Result run(SDKTestSuite& sdk, evmc_vm* vm, const Address& target,
             bool isStatic, bool input, uint64_t value, bool nested = false) {
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(100), uint64_t(3)));
    accounts.emplace(target, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(0)));
    if (nested) {
      auto code = std::make_shared<Bytes>(nestedCode(isStatic, target[19], Byte(value), input));
      auto account = NonNullUniquePtr<Account>(uint256_t(100), uint64_t(1));
      account->code = code;
      account->codeHash = Utils::sha3(*code);
      account->contractType = ContractType::EVM;
      accounts.emplace(caller, std::move(account));
      evmContracts.emplace(Utils::sha3(*code), code);
    }
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    Gas gas(1'000'000);
    const uint256_t sentValue = value;
    const uint256_t zeroValue = 0;
    const Bytes data = input ? Bytes{0xa5} : Bytes{};
    const Bytes emptyData;
    Result result;
    {
      ContractHost host(vm, sdk.getStorage(), Hash{}, context);
      try {
        if (nested) {
          EncodedCallMessage msg(sender, caller, gas, zeroValue, View<Bytes>(emptyData));
          result.output = host.execute(msg);
        } else if (isStatic) {
          EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(data));
          result.output = host.execute(msg);
        } else {
          EncodedCallMessage msg(sender, target, gas, sentValue, View<Bytes>(data));
          result.output = host.execute(msg);
        }
        result.succeeded = true;
      } catch (const std::exception&) {
        result.succeeded = false;
      }
    }
    result.gasLeft = uint64_t(gas);
    result.senderBalance = accounts.at(sender)->balance;
    result.targetBalance = accounts.at(target)->balance;
    result.callerBalance = nested ? accounts.at(caller)->balance : 0;
    result.senderNonce = accounts.at(sender)->nonce;
    result.events = context.getEvents().size();
    return result;
  }
}

TEST_CASE("Zero address follows ordinary no-code routing in the normal host",
          "[integration][contract][precompiles][zero-routing]") {
  using namespace TPrecompileZeroRouting;
  auto sdk = SDKTestSuite::createNewEnvironment("PrecompileZeroRoutingRoot");
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  for (const bool isStatic : {false, true}) {
    for (const bool input : {false, true}) {
      for (const uint64_t value : {uint64_t(0), uint64_t(7)}) {
        if (isStatic && value) continue; // STATICCALL cannot carry value.
        const auto control = run(sdk, vm.get(), adjacent, isStatic, input, value);
        const auto actual = run(sdk, vm.get(), zero, isStatic, input, value);
        CAPTURE(isStatic, input, value);
        REQUIRE(control.succeeded == !input);
        REQUIRE(control.output.empty());
        REQUIRE(control.gasLeft == 1'000'000 - 21'000);
        REQUIRE(control.senderBalance == uint256_t(100 - (input ? 0 : value)));
        REQUIRE(control.targetBalance == uint256_t(input ? 0 : value));
        REQUIRE(control.senderNonce == 3);
        REQUIRE(control.events == 0);
        REQUIRE(actual.succeeded == control.succeeded);
        REQUIRE(actual.output == control.output);
        REQUIRE(actual.gasLeft == control.gasLeft);
        REQUIRE(actual.senderBalance == control.senderBalance);
        REQUIRE(actual.targetBalance == control.targetBalance);
        REQUIRE(actual.senderNonce == control.senderNonce);
        REQUIRE(actual.events == control.events);
      }
    }
  }
}

TEST_CASE("Nested EVM zero calls match ordinary no-code calls",
          "[integration][contract][precompiles][zero-routing]") {
  using namespace TPrecompileZeroRouting;
  auto sdk = SDKTestSuite::createNewEnvironment("PrecompileZeroRoutingNested");
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  for (const bool isStatic : {false, true}) {
    for (const bool input : {false, true}) {
      for (const uint64_t value : {uint64_t(0), uint64_t(7)}) {
        if (isStatic && value) continue;
        const auto control = run(sdk, vm.get(), adjacent, isStatic, input, value, true);
        const auto actual = run(sdk, vm.get(), zero, isStatic, input, value, true);
        CAPTURE(isStatic, input, value);
        REQUIRE(control.succeeded);
        REQUIRE(actual.succeeded);
        REQUIRE(control.output.size() == 32);
        REQUIRE(control.output.back() == Byte(!input));
        REQUIRE(actual.output == control.output);
        REQUIRE(actual.gasLeft == control.gasLeft);
        REQUIRE(actual.senderBalance == control.senderBalance);
        REQUIRE(actual.targetBalance == control.targetBalance);
        REQUIRE(actual.callerBalance == control.callerBalance);
        REQUIRE(actual.senderNonce == control.senderNonce);
        REQUIRE(actual.events == control.events);
        REQUIRE(actual.targetBalance == uint256_t(input ? 0 : value));
        REQUIRE(actual.callerBalance == uint256_t(100 - (input ? 0 : value)));
        REQUIRE(actual.senderNonce == 3);
        REQUIRE(actual.events == 0);
      }
    }
  }
}

TEST_CASE("Existing precompile address set remains registered",
          "[integration][contract][precompiles][zero-routing]") {
  using namespace TPrecompileZeroRouting;
  PrecompiledContractExecutor executor{RandomGen(Hash{})};
  REQUIRE_FALSE(executor.isPrecompiled(zero));
  REQUIRE_FALSE(executor.isPrecompiled(adjacent));
  for (Byte last = 1; last <= 5; ++last) {
    Address address{};
    address[19] = last;
    REQUIRE(executor.isPrecompiled(address));
  }
  Address blake{};
  blake[19] = 9;
  REQUIRE(executor.isPrecompiled(blake));
  REQUIRE(executor.isPrecompiled(randomness));
}

namespace {

// Independent literal reference for the fixed 128-byte ECRECOVER window.
// The expected returndata below is constructed from raw bytes only, never
// from the production precompile's own output.
Bytes ecWord(const uint256_t& value) {
  const auto bytes = UintConv::uint256ToBytes(value);
  return Bytes(bytes.begin(), bytes.end());
}

Bytes ecJoin(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto& part : parts) {
    out.insert(out.end(), part.begin(), part.end());
  }
  return out;
}

const Bytes EC_HASH = Utils::makeBytes(bytes::hex("0x456e9aea5e197a1f1af7a3e85a3212fa4049a3ba34c2289b4c860fc0b0c64ef3"));
const Bytes EC_R = Utils::makeBytes(bytes::hex("0x9242685bf161793cc25603c231bc2f568eb630ea16aa137d2664ac8038825608"));
const Bytes EC_S = Utils::makeBytes(bytes::hex("0x4f8ae3bd7535248d0bd448298cc2e2071e56992d0774dc340c368ae950852ada"));
const Bytes EC_N = Utils::makeBytes(bytes::hex("0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141"));
const Bytes EC_V27 = Utils::makeBytes(bytes::hex("0x000000000000000000000000000000000000000000000000000000000000001b"));
const Bytes EC_V28 = Utils::makeBytes(bytes::hex("0x000000000000000000000000000000000000000000000000000000000000001c"));
const Bytes EC_EXPECTED = Utils::makeBytes(bytes::hex("0x0000000000000000000000007156526fbd7a3c72969b54f64e42c10fbb768c8a"));

Bytes ecCall(const Bytes& input, uint64_t gasLimit = 3000) {
  Gas gas(gasLimit);
  return precompiles::ecrecover(input, gas);
}

Bytes ecCallTracked(const Bytes& input, uint256_t& gasLeft, uint64_t gasLimit = 3000) {
  Gas gas(gasLimit);
  const Bytes output = precompiles::ecrecover(input, gas);
  gasLeft = uint256_t(gas);
  return output;
}

} // namespace

TEST_CASE("ECRECOVER fixed 128-byte input window (integration)",
          "[integration][contract][precompiles][ecrecover-window]") {
  const uint256_t n = UintConv::bytesToUint256(View<Bytes>(EC_N));
  const Bytes window = ecJoin({EC_HASH, EC_V28, EC_R, EC_S});

  SECTION("valid v=28 returns exactly one left-padded address word") {
    Gas gas(3000);
    const Bytes output = precompiles::ecrecover(window, gas);
    REQUIRE(output.size() == 32);
    REQUIRE(output == EC_EXPECTED);
    REQUIRE(uint256_t(gas) == 0);
  }

  SECTION("valid v=27 returns a full 32-byte address word") {
    const Bytes output = ecCall(ecJoin({EC_HASH, EC_V27, EC_R, EC_S}));
    const Address expectedAddress = precompiles::ecrecover(Hash(EC_HASH), 27, Hash(EC_R), Hash(EC_S));
    REQUIRE(output.size() == 32);
    REQUIRE(output == ABI::Encoder::encodeData(expectedAddress));
    REQUIRE(output != EC_EXPECTED);
  }

  SECTION("dirty full-width v is rejected instead of narrowed") {
    const Bytes dirtyV = Utils::makeBytes(bytes::hex("0x010000000000000000000000000000000000000000000000000000000000001c"));
    uint256_t gasLeft = 1;
    const Bytes output = ecCallTracked(ecJoin({EC_HASH, dirtyV, EC_R, EC_S}), gasLeft);
    REQUIRE(output.empty());
    REQUIRE(output.size() == 0);
    REQUIRE(gasLeft == 0);
  }

  SECTION("invalid v words are rejected") {
    for (const auto& v : std::vector<uint256_t>{uint256_t(0), uint256_t(1), uint256_t(26),
                                                uint256_t(29), uint256_t(255), uint256_t(256)}) {
      uint256_t gasLeft = 1;
      REQUIRE(ecCallTracked(ecJoin({EC_HASH, ecWord(v), EC_R, EC_S}), gasLeft).empty());
      REQUIRE(gasLeft == 0);
    }
  }

  SECTION("zero and out-of-range r and s are rejected") {
    for (const auto& r : std::vector<uint256_t>{uint256_t(0), n, n + 1}) {
      uint256_t gasLeft = 1;
      REQUIRE(ecCallTracked(ecJoin({EC_HASH, EC_V28, ecWord(r), EC_S}), gasLeft).empty());
      REQUIRE(gasLeft == 0);
    }
    for (const auto& s : std::vector<uint256_t>{uint256_t(0), n, n + 1}) {
      uint256_t gasLeft = 1;
      REQUIRE(ecCallTracked(ecJoin({EC_HASH, EC_V28, EC_R, ecWord(s)}), gasLeft).empty());
      REQUIRE(gasLeft == 0);
    }
  }

  SECTION("in-range r and s boundaries stay consistent with checked recovery") {
    for (const auto& r : std::vector<uint256_t>{uint256_t(1), n - 1}) {
      const Bytes rWord = ecWord(r);
      const Bytes output = ecCall(ecJoin({EC_HASH, EC_V28, rWord, EC_S}));
      const Address expectedAddress = precompiles::ecrecover(Hash(EC_HASH), 28, Hash(rWord), Hash(EC_S));
      REQUIRE(output.size() == (expectedAddress == Address{} ? 0 : 32));
      REQUIRE(output == (expectedAddress == Address{} ? Bytes{} : ABI::Encoder::encodeData(expectedAddress)));
    }
    for (const auto& s : std::vector<uint256_t>{uint256_t(1), n - 1}) {
      const Bytes sWord = ecWord(s);
      const Bytes output = ecCall(ecJoin({EC_HASH, EC_V28, EC_R, sWord}));
      const Address expectedAddress = precompiles::ecrecover(Hash(EC_HASH), 28, Hash(EC_R), Hash(sWord));
      REQUIRE(output.size() == (expectedAddress == Address{} ? 0 : 32));
      REQUIRE(output == (expectedAddress == Address{} ? Bytes{} : ABI::Encoder::encodeData(expectedAddress)));
    }
  }

  SECTION("failed recovery returns empty returndata") {
    // x = 5 is not on secp256k1 (5^3 + 7 = 132 is a quadratic non-residue),
    // so recid 0 with r = 5 has no recoverable point and must return empty bytes.
    const Bytes failingR = ecWord(uint256_t(5));
    uint256_t gasLeft = 1;
    const Bytes output = ecCallTracked(ecJoin({EC_HASH, EC_V27, failingR, ecWord(uint256_t(1))}), gasLeft);
    REQUIRE(output.empty());
    REQUIRE(output.size() == 0);
    REQUIRE(gasLeft == 0);
  }

  SECTION("partial window right-pads to an independent literal address") {
    // Independent vector: R = G, hash = 0x68, v = 27, r = Gx and s = Gx + 0x68.
    // Recovery yields Q = G, whose address is the private-key-1 address below.
    // s ends in 0x00, so truncating the last byte and right-padding restores the
    // same 128-byte window and therefore the same literal address.
    const Bytes gx = Utils::makeBytes(bytes::hex("0x79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"));
    const Bytes gs = Utils::makeBytes(bytes::hex("0x79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81800"));
    const Bytes hash = Utils::makeBytes(bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000068"));
    const Bytes fullWindow = ecJoin({hash, EC_V27, gx, gs});
    REQUIRE(fullWindow.size() == 128);
    REQUIRE(fullWindow.back() == Byte(0));
    const Bytes partial(fullWindow.begin(), fullWindow.end() - 1);
    REQUIRE(partial.size() == 127);
    const Bytes expected = Utils::makeBytes(bytes::hex("0x0000000000000000000000007e5f4552091a69125d5dfcb7b8c2659029395bdf"));
    uint256_t gasLeft = 1;
    const Bytes output = ecCallTracked(partial, gasLeft);
    REQUIRE(output.size() == 32);
    REQUIRE(output == expected);
    REQUIRE(gasLeft == 0);
    Gas fullGas(3000);
    REQUIRE(precompiles::ecrecover(fullWindow, fullGas) == expected);
    REQUIRE(uint256_t(fullGas) == 0);
  }

  SECTION("short inputs are right-zero-padded and trailing bytes are ignored") {
    for (const std::size_t length : {std::size_t(1), std::size_t(31), std::size_t(32),
                                     std::size_t(33), std::size_t(64), std::size_t(95),
                                     std::size_t(96), std::size_t(127), std::size_t(128)}) {
      const Bytes input(window.begin(), window.begin() + length);
      Bytes padded(128, Byte(0));
      for (std::size_t i = 0; i < input.size(); ++i) padded[i] = input[i];
      const Bytes hashWord(padded.begin(), padded.begin() + 32);
      const Bytes vWord(padded.begin() + 32, padded.begin() + 64);
      const Bytes rWord(padded.begin() + 64, padded.begin() + 96);
      const Bytes sWord(padded.begin() + 96, padded.begin() + 128);
      const uint256_t v = UintConv::bytesToUint256(View<Bytes>(vWord));
      const uint256_t r = UintConv::bytesToUint256(View<Bytes>(rWord));
      const uint256_t s = UintConv::bytesToUint256(View<Bytes>(sWord));
      Bytes expected{};
      if ((v == 27 || v == 28) && r > 0 && r < n && s > 0 && s < n) {
        const Address expectedAddress = precompiles::ecrecover(
          Hash(hashWord), static_cast<uint8_t>(v), Hash(rWord), Hash(sWord));
        if (expectedAddress != Address{}) expected = ABI::Encoder::encodeData(expectedAddress);
      }
      CAPTURE(length);
      REQUIRE(ecCall(input) == expected);
    }
    REQUIRE(ecCall(window) == EC_EXPECTED);
    const Bytes trailing = ecJoin({window, Utils::makeBytes(bytes::hex("0xdeadbeef"))});
    REQUIRE(ecCall(trailing) == EC_EXPECTED);
  }

  SECTION("high-S signatures are accepted by ECRECOVER") {
    const uint256_t s = UintConv::bytesToUint256(View<Bytes>(EC_S));
    const uint256_t highS = n - s;
    REQUIRE(highS > n / 2);
    const Bytes output = ecCall(ecJoin({EC_HASH, EC_V27, EC_R, ecWord(highS)}));
    REQUIRE(output.size() == 32);
    REQUIRE(output == EC_EXPECTED);
  }

  SECTION("insufficient gas is not relabeled as invalid signature") {
    Gas gas(2999);
    REQUIRE_THROWS(precompiles::ecrecover(window, gas));
    REQUIRE(uint256_t(gas) == 0);
  }

  SECTION("typed wrapper keeps its zero-address result while raw invalid bytes stay empty") {
    const Address invalid = precompiles::ecrecover(Hash(EC_HASH), 29, Hash(EC_R), Hash(EC_S));
    REQUIRE(invalid == Address{});
    REQUIRE(ecCall(ecJoin({EC_HASH, ecWord(uint256_t(29)), EC_R, EC_S})).empty());
    const Address expectedResult = bytes::hex("0x7156526fbd7a3c72969b54f64e42c10fbb768c8a");
    REQUIRE(precompiles::ecrecover(Hash(EC_HASH), 28, Hash(EC_R), Hash(EC_S)) == expectedResult);
  }
}

namespace TPrecompileEcRecoverHost {
  constexpr Address sender = bytes::hex("0x00dead00665771855a34155f5e7405489df2c3c6");
  constexpr Address target = bytes::hex("0x0000000000000000000000000000000000000001");

  struct HostResult {
    bool succeeded = false;
    Bytes output;
    uint64_t gasLeft = 0;
    uint256_t senderBalance = 0;
    uint256_t targetBalance = 0;
    uint64_t senderNonce = 0;
    size_t events = 0;
  };

  HostResult run(SDKTestSuite& sdk, evmc_vm* vm, bool isStatic, const Bytes& data,
                 uint64_t gasLimit, uint64_t value) {
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(100), uint64_t(3)));
    accounts.emplace(target, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(0)));
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    Gas gas(gasLimit);
    HostResult result;
    {
      ContractHost host(vm, sdk.getStorage(), Hash{}, context);
      try {
        if (isStatic) {
          EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(data));
          result.output = host.execute(msg);
        } else {
          EncodedCallMessage msg(sender, target, gas, uint256_t(value), View<Bytes>(data));
          result.output = host.execute(msg);
        }
        result.succeeded = true;
      } catch (const std::exception&) {
        result.succeeded = false;
      }
    }
    result.gasLeft = uint64_t(gas);
    result.senderBalance = accounts.at(sender)->balance;
    result.targetBalance = accounts.at(target)->balance;
    result.senderNonce = accounts.at(sender)->nonce;
    result.events = context.getEvents().size();
    return result;
  }
}

TEST_CASE("ECRECOVER raw CALL and STATICCALL distinguish invalid returndata",
          "[integration][contract][precompiles][ecrecover-window]") {
  using namespace TPrecompileEcRecoverHost;
  auto sdk = SDKTestSuite::createNewEnvironment("PrecompileEcRecoverHost");
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  const Bytes window = ecJoin({EC_HASH, EC_V28, EC_R, EC_S});
  const Bytes invalidWindow = ecJoin({EC_HASH, ecWord(uint256_t(29)), EC_R, EC_S});
  for (const bool isStatic : {false, true}) {
    const auto valid = run(sdk, vm.get(), isStatic, window, 1'000'000, 0);
    const auto invalid = run(sdk, vm.get(), isStatic, invalidWindow, 1'000'000, 0);
    CAPTURE(isStatic);
    REQUIRE(valid.succeeded);
    REQUIRE(invalid.succeeded);
    REQUIRE(valid.output.size() == 32);
    REQUIRE(valid.output == EC_EXPECTED);
    REQUIRE(invalid.output.empty());
    REQUIRE(invalid.output.size() == 0);
    REQUIRE(valid.gasLeft == invalid.gasLeft);
    REQUIRE(valid.senderBalance == uint256_t(100));
    REQUIRE(valid.senderNonce == 3);
    REQUIRE(valid.events == 0);
    REQUIRE(invalid.senderBalance == uint256_t(100));
    REQUIRE(invalid.senderNonce == 3);
    REQUIRE(invalid.events == 0);
  }
  // An outer call that cannot pay the 3,000 gas fails and rolls back value and
  // state; it is not reported as a successful invalid-signature result.
  const auto low = run(sdk, vm.get(), false, window, 22'000, 7);
  REQUIRE_FALSE(low.succeeded);
  // The outer call consumes its whole gas budget: 21,000 intrinsic plus the
  // precompile's 3,000 requirement cannot both be paid from 22,000, so the
  // failed call is charged down to zero rather than leaking leftover gas.
  REQUIRE(low.gasLeft == 0);
  REQUIRE(low.senderBalance == uint256_t(100));
  REQUIRE(low.targetBalance == uint256_t(0));
  REQUIRE(low.senderNonce == 3);
  REQUIRE(low.events == 0);
}

