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

