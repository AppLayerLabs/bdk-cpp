/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

// The deterministic trace-persistence regression below must arm
// DB::StatusInjection on Storage's blocksDb handle. Storage does not expose
// that handle publicly, and the very same test source has to compile against
// the unpatched baseline production source, so only this header's access
// specifiers are relaxed for the declaration. Access specifiers do not affect
// object layout, mangling, or runtime behavior. The dependencies of
// core/storage.h are included normally first so that only Storage itself is
// affected.
#include "utils/db.h"
#include "utils/randomgen.h"
#include "utils/safehash.h"
#include "utils/options.h"
#include "utils/eventsdb.h"
#include "contract/calltracer.h"
#include "contract/event.h"
#define private public
#include "core/storage.h"
#undef private
#include "core/blockchain.h"
#include "contract/contracthost.h"
#include "evmone/evmone.h"

#include "contract/calltracer.h"

#include "contract/templates/standards/erc20.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/simplecontract.h"

#include "utils/uintconv.h"

#include "bytes/hex.h"

#include "contract/encodedmessages.h"
#include "contract/packedmessages.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

#include <cstdio>

#include "utils/logger.h"

#include "../../sdktestsuite.hpp"

static const Bytes testBytecode = Hex::toBytes("0x608060405234801561001057600080fd5b50610219806100206000396000f3fe608060405234801561001057600080fd5b50600436106100415760003560e01c80631003e2d2146100465780634fa522db14610062578063853255cc14610092575b600080fd5b610060600480360381019061005b9190610129565b6100b0565b005b61007c60048036038101906100779190610129565b6100cb565b6040516100899190610165565b60405180910390f35b61009a6100e5565b6040516100a79190610165565b60405180910390f35b806000808282546100c191906101af565b9250508190555050565b60006100d6826100b0565b6100de6100e5565b9050919050565b60008054905090565b600080fd5b6000819050919050565b610106816100f3565b811461011157600080fd5b50565b600081359050610123816100fd565b92915050565b60006020828403121561013f5761013e6100ee565b5b600061014d84828501610114565b91505092915050565b61015f816100f3565b82525050565b600060208201905061017a6000830184610156565b92915050565b7f4e487b7100000000000000000000000000000000000000000000000000000000600052601160045260246000fd5b60006101ba826100f3565b91506101c5836100f3565b92508282019050808211156101dd576101dc610180565b5b9291505056fea264697066735822122010806f8bd0eb78dd8bf1e05d0621ad54dfe78cd22c6a67e02decd89cd4a2208064736f6c63430008130033");
static const Bytes testProxyBytecode = Hex::toBytes("0x608060405234801561001057600080fd5b50610341806100206000396000f3fe608060405234801561001057600080fd5b50600436106100365760003560e01c80637714eaca1461003b5780638e6113211461006b575b600080fd5b61005560048036038101906100509190610232565b61009b565b6040516100629190610281565b60405180910390f35b6100856004803603810190610080919061029c565b610121565b6040516100929190610281565b60405180910390f35b60008273ffffffffffffffffffffffffffffffffffffffff16634fa522db836040518263ffffffff1660e01b81526004016100d69190610281565b6020604051808303816000875af11580156100f5573d6000803e3d6000fd5b505050506040513d601f19601f8201168201806040525081019061011991906102de565b905092915050565b60008173ffffffffffffffffffffffffffffffffffffffff1663853255cc6040518163ffffffff1660e01b8152600401602060405180830381865afa15801561016e573d6000803e3d6000fd5b505050506040513d601f19601f8201168201806040525081019061019291906102de565b9050919050565b600080fd5b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b60006101c98261019e565b9050919050565b6101d9816101be565b81146101e457600080fd5b50565b6000813590506101f6816101d0565b92915050565b6000819050919050565b61020f816101fc565b811461021a57600080fd5b50565b60008135905061022c81610206565b92915050565b6000806040838503121561024957610248610199565b5b6000610257858286016101e7565b92505060206102688582860161021d565b9150509250929050565b61027b816101fc565b82525050565b60006020820190506102966000830184610272565b92915050565b6000602082840312156102b2576102b1610199565b5b60006102c0848285016101e7565b91505092915050565b6000815190506102d881610206565b92915050565b6000602082840312156102f4576102f3610199565b5b6000610302848285016102c9565b9150509291505056fea26469706673582212201c63da23a5ecb525a33d51b61ad178576a9dbc8733cc98401d2be1db76021bbf64736f6c63430008130033");
static const Bytes bankBytecode = Hex::toBytes("0x608060405234801561001057600080fd5b5061032d806100206000396000f3fe60806040526004361061003f5760003560e01c80631b9265b8146100445780632e1a7d4d1461004e578063b69ef8a814610077578063b6b55f25146100a2575b600080fd5b61004c6100cb565b005b34801561005a57600080fd5b506100756004803603810190610070919061018c565b6100cd565b005b34801561008357600080fd5b5061008c61012d565b60405161009991906101c8565b60405180910390f35b3480156100ae57600080fd5b506100c960048036038101906100c4919061018c565b610136565b005b565b600054811115610112576040517f08c379a000000000000000000000000000000000000000000000000000000000815260040161010990610240565b60405180910390fd5b80600080828254610123919061028f565b9250508190555050565b60008054905090565b8060008082825461014791906102c3565b9250508190555050565b600080fd5b6000819050919050565b61016981610156565b811461017457600080fd5b50565b60008135905061018681610160565b92915050565b6000602082840312156101a2576101a1610151565b5b60006101b084828501610177565b91505092915050565b6101c281610156565b82525050565b60006020820190506101dd60008301846101b9565b92915050565b600082825260208201905092915050565b7f496e73756666696369656e742066756e64730000000000000000000000000000600082015250565b600061022a6012836101e3565b9150610235826101f4565b602082019050919050565b600060208201905081810360008301526102598161021d565b9050919050565b7f4e487b7100000000000000000000000000000000000000000000000000000000600052601160045260246000fd5b600061029a82610156565b91506102a583610156565b92508282039050818111156102bd576102bc610260565b5b92915050565b60006102ce82610156565b91506102d983610156565b92508282019050808211156102f1576102f0610260565b5b9291505056fea264697066735822122039cd50686dd7d95580c137e4e22559d51652bbb6168e491335e61f023637c90064736f6c63430008130033");
static const Bytes userBytecode = Hex::toBytes("0x608060405234801561001057600080fd5b50610286806100206000396000f3fe608060405234801561001057600080fd5b506004361061002b5760003560e01c80637f3358bc14610030575b600080fd5b61004a600480360381019061004591906101b0565b610060565b604051610057919061020b565b60405180910390f35b6000808390508073ffffffffffffffffffffffffffffffffffffffff16632e1a7d4d846040518263ffffffff1660e01b815260040161009f9190610235565b600060405180830381600087803b1580156100b957600080fd5b505af19250505080156100ca575060015b61010b573d80600081146100fa576040519150601f19603f3d011682016040523d82523d6000602084013e6100ff565b606091505b50600092505050610111565b60019150505b92915050565b600080fd5b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b60006101478261011c565b9050919050565b6101578161013c565b811461016257600080fd5b50565b6000813590506101748161014e565b92915050565b6000819050919050565b61018d8161017a565b811461019857600080fd5b50565b6000813590506101aa81610184565b92915050565b600080604083850312156101c7576101c6610117565b5b60006101d585828601610165565b92505060206101e68582860161019b565b9150509250929050565b60008115159050919050565b610205816101f0565b82525050565b600060208201905061022060008301846101fc565b92915050565b61022f8161017a565b82525050565b600060208201905061024a6000830184610226565b9291505056fea2646970667358221220e204f7b085aefaf07b3264168721ab936407e278559be3bc40986bb0c9cde0d264736f6c63430008130033");

struct TestWrapper {
  uint256_t sum() const { return 0; }
  void add(const uint256_t& val) { }
  uint256_t addAndReturn(const uint256_t& val) { return 0; }

  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<TestWrapper>(
      std::vector<std::string>{},
      std::make_tuple("sum", &TestWrapper::sum, FunctionTypes::View, std::vector<std::string>{}),
      std::make_tuple("add", &TestWrapper::add, FunctionTypes::View, std::vector<std::string>{"val"}),
      std::make_tuple("addAndReturn", &TestWrapper::addAndReturn, FunctionTypes::View, std::vector<std::string>{"val"})
    );
  }
};

struct TestProxyWrapper {
  uint256_t sumOf(const Address& addr) const { return 0; }
  uint256_t addToAndReturn(const Address& addr, const uint256_t& val) { return 0; }

  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<TestProxyWrapper>(
      std::vector<std::string>{},

      std::make_tuple("sumOf", &TestProxyWrapper::sumOf, FunctionTypes::View, std::vector<std::string>{"addr"}),
      std::make_tuple("addToAndReturn", &TestProxyWrapper::addToAndReturn, FunctionTypes::View, std::vector<std::string>{"addr", "val"})
    );
  }
};

struct BankWrapper {
  uint256_t balance() const { return 0; }
  void deposit(const uint256_t& amount) {}
  void withdraw(const uint256_t& amount) {}
  void pay() {}

  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<BankWrapper>(
      std::vector<std::string>{},
      std::make_tuple("balance", &BankWrapper::balance, FunctionTypes::View, std::vector<std::string>{}),
      std::make_tuple("deposit", &BankWrapper::deposit, FunctionTypes::NonPayable, std::vector<std::string>{"amount"}),
      std::make_tuple("withdraw", &BankWrapper::withdraw, FunctionTypes::NonPayable, std::vector<std::string>{"amount"}),
      std::make_tuple("pay", &BankWrapper::pay, FunctionTypes::Payable, std::vector<std::string>{})
    );
  }
};

struct UserWrapper {
  bool tryWithdraw(const Address& bank_addr, const uint256_t& amount) { return false; }

  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<UserWrapper>(
      std::vector<std::string>{},
      std::make_tuple("tryWithdraw", &UserWrapper::tryWithdraw, FunctionTypes::NonPayable, std::vector<std::string>{"bank_addr", "amount"})
    );
  }
};

namespace {
  // Result types used by the diagnostic-encoding oracle below. Their ABI
  // encoders are specialized (further down, before first use) to fail *after*
  // the wrapped handler has already returned successfully.
  struct CallTracerEncodingFailureResult { uint256_t value; };
  struct CallTracerAllocationFailureResult { uint256_t value; };

  struct CallTracerEncodingFailureTarget {
    CallTracerEncodingFailureResult compute() { return CallTracerEncodingFailureResult{uint256_t(7)}; }
  };

  struct CallTracerAllocationFailureTarget {
    CallTracerAllocationFailureResult compute() { return CallTracerAllocationFailureResult{uint256_t(9)}; }
  };
}

namespace ABI::Encoder {
  /// Recoverable diagnostic encoding error: must not rewrite a success.
  template <> struct TypeEncoder<CallTracerEncodingFailureResult> {
    static Bytes encode(const CallTracerEncodingFailureResult&) {
      throw std::runtime_error("diagnostic encoding failed");
    }
  };

  /// Nonrecoverable allocation failure: must be rethrown, not swallowed.
  template <> struct TypeEncoder<CallTracerAllocationFailureResult> {
    static Bytes encode(const CallTracerAllocationFailureResult&) {
      throw std::bad_alloc{};
    }
  };
}

namespace TCallTracer {
  TEST_CASE("CallTracer Tests", "[integration][contract][calltracer]") {
    SECTION("EVM Single Call") {

      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("TestTraceContracts");

      const Address contractAddress = sdk.deployBytecode(testBytecode);

      uint256_t res;

      sdk.callViewFunction(contractAddress, &TestWrapper::sum);
      REQUIRE(res == 0);

      Hash txHash = sdk.callFunction(contractAddress, &TestWrapper::add, uint256_t(33));

      std::optional<trace::Call> callTrace = sdk.getStorage().getCallTrace(txHash);
      REQUIRE(callTrace);

      REQUIRE(callTrace->type == trace::CallType::CALL);
      REQUIRE(callTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(callTrace->to == contractAddress);
      REQUIRE(callTrace->value == FixedBytes<32>());
      // TODO: gas and gasUsed?
      REQUIRE(FixedBytes<32>(callTrace->input | std::views::drop(4)) == FixedBytes<32>(UintConv::uint256ToBytes(uint256_t(33))));

      REQUIRE(callTrace->output == Bytes());
      REQUIRE(callTrace->calls.empty());

      res = sdk.callViewFunction(contractAddress, &TestWrapper::sum);
      REQUIRE(res == 33);

      txHash = sdk.callFunction(contractAddress, &TestWrapper::addAndReturn, uint256_t(66));

      callTrace = sdk.getStorage().getCallTrace(txHash);
      REQUIRE(callTrace);

      REQUIRE(callTrace->type == trace::CallType::CALL);
      REQUIRE(callTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(callTrace->to == contractAddress);
      REQUIRE(callTrace->value == FixedBytes<32>());
      // TODO: gas and gasUsed?
      REQUIRE(FixedBytes<32>(callTrace->input | std::views::drop(4)) == FixedBytes<32>(UintConv::uint256ToBytes(uint256_t(66))));

      REQUIRE(callTrace->output == Utils::makeBytes(UintConv::uint256ToBytes(uint256_t(99))));
      REQUIRE(callTrace->calls.empty());

      res = sdk.callViewFunction(contractAddress, &TestWrapper::sum);
      REQUIRE(res == 99);
    }

    SECTION("EVM Nested Calls") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("TestTraceContracts");
      const Address testContractAddress = sdk.deployBytecode(testBytecode);
      const Address testProxyContractAddress = sdk.deployBytecode(testProxyBytecode);

      uint256_t res;

      res = sdk.callViewFunction(testContractAddress, &TestWrapper::sum);
      REQUIRE(res == 0);

      sdk.callFunction(testContractAddress, &TestWrapper::add, uint256_t(45));

      res = sdk.callViewFunction(testProxyContractAddress, &TestProxyWrapper::sumOf, testContractAddress);
      REQUIRE(res == 45);

      const Hash txHash = sdk.callFunction(testProxyContractAddress, &TestProxyWrapper::addToAndReturn, testContractAddress, uint256_t(55));
      std::optional<trace::Call> callTrace = sdk.getStorage().getCallTrace(txHash);
      REQUIRE(callTrace);

      REQUIRE(callTrace->type == trace::CallType::CALL);
      REQUIRE(callTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(callTrace->to == testProxyContractAddress);
      REQUIRE(callTrace->value == FixedBytes<32>());
      // TODO: gas and gasUsed
      REQUIRE(Address(callTrace->input | std::views::drop(16) | std::views::take(20)) == testContractAddress);
      REQUIRE(FixedBytes<32>(callTrace->input | std::views::drop(36)) == FixedBytes<32>(UintConv::uint256ToBytes(uint256_t(55))));

      REQUIRE(callTrace->output == Utils::makeBytes(UintConv::uint256ToBytes(uint256_t(100))));
      REQUIRE(callTrace->calls.size() == 1);

      const trace::Call& nestedCall = callTrace->calls.front();

      REQUIRE(nestedCall.type == trace::CallType::CALL);
      REQUIRE(nestedCall.from == testProxyContractAddress);
      REQUIRE(nestedCall.to == testContractAddress);
      REQUIRE(nestedCall.value == FixedBytes<32>());
      REQUIRE(FixedBytes<32>(nestedCall.input | std::views::drop(4)) == FixedBytes<32>(UintConv::uint256ToBytes(uint256_t(55))));

      REQUIRE(nestedCall.output == Utils::makeBytes(UintConv::uint256ToBytes(uint256_t(100))));
      REQUIRE(nestedCall.calls.empty());

      res = sdk.callViewFunction(testContractAddress, &TestWrapper::sum);
      REQUIRE(res == 100);
    }

    SECTION("Native Contracts") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("TestCallTracerOfErc20Wrapper");

      const Address erc20 = sdk.deployContract<ERC20>(
        std::string("TestToken"), std::string("TST"), uint8_t(18), uint256_t("1000000000000000000")
      );

      const Address erc20Wrapper = sdk.deployContract<ERC20Wrapper>();
      const Address owner = sdk.getChainOwnerAccount().address;

      for (const auto& [name, address] : sdk.getState().getCppContracts()) {
        if (name == "ERC20")
          REQUIRE(address == erc20);
        else if (name == "ERC20Wrapper")
          REQUIRE(address == erc20Wrapper);
      }

      const Hash approveTx = sdk.callFunction(erc20, &ERC20::approve, erc20Wrapper, uint256_t("500000000000000000"));
      const Hash depositTx = sdk.callFunction(erc20Wrapper, &ERC20Wrapper::deposit, erc20, uint256_t("500000000000000000"));

      const auto approveCallTrace = sdk.getStorage().getCallTrace(approveTx);
      const auto depositCallTrace = sdk.getStorage().getCallTrace(depositTx);

      REQUIRE(erc20Wrapper == Address(Hex::toBytes("0x9787db777ee6ee9ea1097dad27f20128b2e9d086")));
      REQUIRE(approveCallTrace);
      REQUIRE(approveCallTrace->type == trace::CallType::CALL);
      REQUIRE(approveCallTrace->status == trace::CallStatus::SUCCEEDED);
      REQUIRE(approveCallTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(approveCallTrace->to == erc20);
      REQUIRE(approveCallTrace->value == FixedBytes<32>());
      REQUIRE(approveCallTrace->input == Hex::toBytes("0x095ea7b30000000000000000000000009787db777ee6ee9ea1097dad27f20128b2e9d08600000000000000000000000000000000000000000000000006f05b59d3b20000"));
      REQUIRE(approveCallTrace->output == Utils::makeBytes(bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000001")));
      REQUIRE(approveCallTrace->calls.empty());

      REQUIRE(erc20 == Address(Hex::toBytes("0x5c9bb9e1271b23795d9431174842fc5c52912d71")));
      REQUIRE(depositCallTrace);
      REQUIRE(depositCallTrace->type == trace::CallType::CALL);
      REQUIRE(depositCallTrace->status == trace::CallStatus::SUCCEEDED);
      REQUIRE(depositCallTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(depositCallTrace->to == erc20Wrapper);
      REQUIRE(depositCallTrace->value == FixedBytes<32>());
      REQUIRE(depositCallTrace->input == Hex::toBytes("0x47e7ef240000000000000000000000005c9bb9e1271b23795d9431174842fc5c52912d7100000000000000000000000000000000000000000000000006f05b59d3b20000"));
      REQUIRE(depositCallTrace->output == Bytes());
      REQUIRE(!depositCallTrace->calls.empty());
      REQUIRE(depositCallTrace->calls[0].type == trace::CallType::CALL);
      REQUIRE(depositCallTrace->calls[0].status == trace::CallStatus::SUCCEEDED);
      REQUIRE(depositCallTrace->calls[0].from == erc20Wrapper);
      REQUIRE(depositCallTrace->calls[0].to == erc20);
      REQUIRE(depositCallTrace->calls[0].value == FixedBytes<32>());
      REQUIRE(depositCallTrace->calls[0].input == Hex::toBytes("0x23b872dd00000000000000000000000000dead00665771855a34155f5e7405489df2c3c60000000000000000000000009787db777ee6ee9ea1097dad27f20128b2e9d08600000000000000000000000000000000000000000000000006f05b59d3b20000"));
      REQUIRE(depositCallTrace->calls[0].output == Hex::toBytes("0x0000000000000000000000000000000000000000000000000000000000000001"));
      REQUIRE(depositCallTrace->calls[0].calls.empty());
    }

    SECTION("Errors and payable functions") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("TestCallTracingErrosAndPays");

      const Address bankAddress = sdk.deployBytecode(bankBytecode);
      const Address userAddress = sdk.deployBytecode(userBytecode);

      uint256_t res = sdk.callViewFunction(bankAddress, &BankWrapper::balance);
      REQUIRE(res == 0);

      const Hash depositTxHash = sdk.callFunction(bankAddress, &BankWrapper::deposit, uint256_t(500));
      res = sdk.callViewFunction(bankAddress, &BankWrapper::balance);
      REQUIRE(res == 500);

      const Hash invalidWithdrawTxHash = sdk.callFunction(userAddress, &UserWrapper::tryWithdraw, bankAddress, uint256_t(501));
      const Hash validWithdrawTxHash = sdk.callFunction(userAddress, &UserWrapper::tryWithdraw, bankAddress, uint256_t(300));
      const Hash payTxHash = sdk.callFunction(bankAddress, &BankWrapper::pay, uint256_t(4568));

      const auto errorCallTrace = sdk.getStorage().getCallTrace(invalidWithdrawTxHash);
      const auto successCallTrace = sdk.getStorage().getCallTrace(validWithdrawTxHash);
      const auto payCallTrace = sdk.getStorage().getCallTrace(payTxHash);

      REQUIRE(bankAddress == Address(Hex::toBytes("5c9bb9e1271b23795d9431174842fc5c52912d71")));
      REQUIRE(userAddress == Address(Hex::toBytes("9787db777ee6ee9ea1097dad27f20128b2e9d086")));
      REQUIRE(errorCallTrace);
      REQUIRE(errorCallTrace->type == trace::CallType::CALL);
      REQUIRE(errorCallTrace->status == trace::CallStatus::SUCCEEDED);
      REQUIRE(errorCallTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(errorCallTrace->to == userAddress);
      REQUIRE(errorCallTrace->value == FixedBytes<32>());
      REQUIRE(errorCallTrace->input == Hex::toBytes("0x7f3358bc0000000000000000000000005c9bb9e1271b23795d9431174842fc5c52912d7100000000000000000000000000000000000000000000000000000000000001f5"));
      REQUIRE(errorCallTrace->output == Bytes(32));
      REQUIRE(!errorCallTrace->calls.empty());
      REQUIRE(errorCallTrace->calls[0].type == trace::CallType::CALL);
      REQUIRE(errorCallTrace->calls[0].status == trace::CallStatus::EXECUTION_REVERTED);
      REQUIRE(errorCallTrace->calls[0].from == userAddress);
      REQUIRE(errorCallTrace->calls[0].to == bankAddress);
      REQUIRE(errorCallTrace->calls[0].value == FixedBytes<32>());
      REQUIRE(errorCallTrace->calls[0].input == Hex::toBytes("0x2e1a7d4d00000000000000000000000000000000000000000000000000000000000001f5"));
      REQUIRE(errorCallTrace->calls[0].output == Hex::toBytes("08c379a00000000000000000000000000000000000000000000000000000000000000020000000000000000000000000000000000000000000000000000000000000014b45564d20436f6e747261637420657865637574696f6e206661696c656420776974682022496e73756666696369656e742066756e64732220776974682074686520646565706573742044454c4547415445442043414c4c206661696c2066726f6d3a2030783937383764623737376565366565396561313039376461643237663230313238623265396430383620746f3a2030783563396262396531323731623233373935643934333131373438343266633563353239313264373120636f646520616464726573733a2030783563396262396531323731623233373935643934333131373438343266633563353239313264373120616e6420696e7075743a203078326531613764346430303030303030303030303030303030303030303030303030303030303030303030303030303030303030303030303030303030303030303030303030316635000000000000000000000000000000000000000000"));
      REQUIRE(errorCallTrace->calls[0].calls.empty());

      REQUIRE(successCallTrace);
      REQUIRE(successCallTrace->type == trace::CallType::CALL);
      REQUIRE(successCallTrace->status == trace::CallStatus::SUCCEEDED);
      REQUIRE(successCallTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(successCallTrace->to == userAddress);
      REQUIRE(successCallTrace->value == FixedBytes<32>());
      REQUIRE(successCallTrace->input == Hex::toBytes("0x7f3358bc0000000000000000000000005c9bb9e1271b23795d9431174842fc5c52912d71000000000000000000000000000000000000000000000000000000000000012c"));
      REQUIRE(successCallTrace->output == Hex::toBytes("0x0000000000000000000000000000000000000000000000000000000000000001"));
      REQUIRE(!successCallTrace->calls.empty());
      REQUIRE(successCallTrace->calls[0].type == trace::CallType::CALL);
      REQUIRE(successCallTrace->calls[0].status == trace::CallStatus::SUCCEEDED);
      REQUIRE(successCallTrace->calls[0].from == userAddress);
      REQUIRE(successCallTrace->calls[0].to == bankAddress);
      REQUIRE(successCallTrace->calls[0].value == FixedBytes<32>());
      REQUIRE(successCallTrace->calls[0].input == Hex::toBytes("0x2e1a7d4d000000000000000000000000000000000000000000000000000000000000012c"));
      REQUIRE(successCallTrace->calls[0].output == Bytes());
      REQUIRE(successCallTrace->calls[0].calls.empty());

      REQUIRE(payCallTrace);
      REQUIRE(payCallTrace->type == trace::CallType::CALL);
      REQUIRE(payCallTrace->status == trace::CallStatus::SUCCEEDED);
      REQUIRE(payCallTrace->from == sdk.getOptions().getChainOwner());
      REQUIRE(payCallTrace->to == bankAddress);
      REQUIRE(payCallTrace->value == FixedBytes<32>(UintConv::uint256ToBytes(uint256_t(4568))));
      REQUIRE(payCallTrace->input == Hex::toBytes("0x1b9265b8"));
      REQUIRE(payCallTrace->output == Bytes());
      REQUIRE(payCallTrace->calls.empty());
    }
  }

  // ---------------------------------------------------------------------------
  // Independent balanced-frame / creation oracle.
  //
  // This drives CallTracer with a deterministic scripted handler. It does not
  // read tracer internals to build expectations: every expected parent/child
  // path, gasUsed and creation outcome is written from the transaction shape
  // below. The same source compiles against the unpatched baseline, where the
  // assertions fail behaviorally (misnested void sibling, missing creation
  // frame) instead of relying on symbols added by the fix.
  // ---------------------------------------------------------------------------

  namespace {
    struct VoidTarget { void noop() {} };

    // Packed (native) call message whose handler result is void, mirroring the
    // deposit/pay path that previously leaked a trace frame.
    struct VoidCallMessage
      : BaseMessage<FromField, ToField, GasField, ValueField, ArgsField<>> {
      using BaseMessage<FromField, ToField, GasField, ValueField, ArgsField<>>::BaseMessage;
      auto method() const { return &VoidTarget::noop; }
    };

    struct ScriptedHandler {
      std::function<Bytes(EncodedCallMessage&)> onCall;
      std::function<void(VoidCallMessage&)> onVoidCall;
      std::function<Address(EncodedCreateMessage&)> onCreate;
      std::function<Address(EncodedSaltCreateMessage&)> onCreate2;

      Bytes onMessage(EncodedCallMessage msg) { return onCall(msg); }
      void onMessage(VoidCallMessage msg) { onVoidCall(msg); }
      Address onMessage(EncodedCreateMessage msg) { return onCreate(msg); }
      Address onMessage(EncodedSaltCreateMessage msg) { return onCreate2(msg); }
    };

    // Packed (native) call messages whose handler returns successfully but
    // whose diagnostic result encoding fails. They exercise the tracer's
    // output-encoding path without touching handler semantics.
    struct EncodingFailureMessage
      : BaseMessage<FromField, ToField, GasField, ValueField, ArgsField<>> {
      using BaseMessage<FromField, ToField, GasField, ValueField, ArgsField<>>::BaseMessage;
      auto method() const { return &CallTracerEncodingFailureTarget::compute; }
    };

    struct AllocationFailureMessage
      : BaseMessage<FromField, ToField, GasField, ValueField, ArgsField<>> {
      using BaseMessage<FromField, ToField, GasField, ValueField, ArgsField<>>::BaseMessage;
      auto method() const { return &CallTracerAllocationFailureTarget::compute; }
    };

    struct EncodingFailureHandler {
      std::function<CallTracerEncodingFailureResult(EncodingFailureMessage&)> onEncodingFailure;
      std::function<CallTracerAllocationFailureResult(AllocationFailureMessage&)> onAllocationFailure;

      CallTracerEncodingFailureResult onMessage(EncodingFailureMessage msg) {
        return onEncodingFailure(msg);
      }

      CallTracerAllocationFailureResult onMessage(AllocationFailureMessage msg) {
        return onAllocationFailure(msg);
      }
    };
  }

  TEST_CASE("CallTracer balanced frames and creation", "[integration][contract][calltracer][calltracer-balanced-frames]") {
    const Address owner = Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
    const Address target = Address(Hex::toBytes("0x00000000000000000000000000000000000000bb"));
    const Address childTarget = Address(Hex::toBytes("0x00000000000000000000000000000000000000cc"));
    const Address createdAddress = Address(Hex::toBytes("0x00000000000000000000000000000000000000dd"));

    SECTION("Two void siblings stay siblings under one root") {
      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas rootGas(1000);
      Gas firstGas(100);
      Gas secondGas(200);
      VoidCallMessage first(owner, childTarget, firstGas, uint256_t(0));
      VoidCallMessage second(owner, childTarget, secondGas, uint256_t(0));
      const Bytes rootInput = Hex::toBytes("0x03");
      EncodedCallMessage root(owner, target, rootGas, uint256_t(0), rootInput);

      tracer.handler().onVoidCall = [&](VoidCallMessage& msg) { msg.gas().use(3); };
      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(10);
        tracer.onMessage(std::move(first));
        tracer.onMessage(std::move(second));
        return Bytes{0xaa};
      };

      const Bytes returned = tracer.onMessage(std::move(root));
      REQUIRE(returned == Bytes{0xaa});
      REQUIRE(tracer.hasCallTrace());

      const trace::Call& rootTrace = tracer.getCallTrace();
      REQUIRE(rootTrace.type == trace::CallType::CALL);
      REQUIRE(rootTrace.status == trace::CallStatus::SUCCEEDED);
      REQUIRE(rootTrace.from == owner);
      REQUIRE(rootTrace.to == target);
      REQUIRE(rootTrace.gas == 1000);
      REQUIRE(rootTrace.gasUsed == 10);

      // Expected tree: two independent void siblings at depth one.
      REQUIRE(rootTrace.calls.size() == 2);

      const trace::Call& firstTrace = rootTrace.calls[0];
      REQUIRE(firstTrace.type == trace::CallType::CALL);
      REQUIRE(firstTrace.from == owner);
      REQUIRE(firstTrace.to == childTarget);
      REQUIRE(firstTrace.gas == 100);
      REQUIRE(firstTrace.gasUsed == 3);
      REQUIRE(firstTrace.calls.empty());

      const trace::Call& secondTrace = rootTrace.calls[1];
      REQUIRE(secondTrace.type == trace::CallType::CALL);
      REQUIRE(secondTrace.from == owner);
      REQUIRE(secondTrace.to == childTarget);
      REQUIRE(secondTrace.gas == 200);
      REQUIRE(secondTrace.gasUsed == 3);
      REQUIRE(secondTrace.calls.empty());
    }

    SECTION("Failed parent unwinds and the next top-level call is a fresh root") {
      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas rootGas(1000);
      Gas childGas(100);
      VoidCallMessage child(owner, childTarget, childGas, uint256_t(0));
      const Bytes rootInput = Hex::toBytes("0x04");
      EncodedCallMessage root(owner, target, rootGas, uint256_t(0), rootInput);

      tracer.handler().onVoidCall = [&](VoidCallMessage& msg) { msg.gas().use(3); };
      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(5);
        tracer.onMessage(std::move(child));
        throw std::runtime_error("boom");
      };

      REQUIRE_THROWS_AS(tracer.onMessage(std::move(root)), std::runtime_error);

      const trace::Call& failed = tracer.getCallTrace();
      REQUIRE(failed.status == trace::CallStatus::EXECUTION_REVERTED);
      REQUIRE(failed.calls.size() == 1);
      REQUIRE(failed.calls[0].status == trace::CallStatus::SUCCEEDED);
      REQUIRE(failed.calls[0].gasUsed == 3);
      REQUIRE(failed.gasUsed == 5);

      // A balanced unwind must leave no stale frame behind: the following
      // top-level call replaces the root instead of nesting under the failure.
      Gas nextGas(300);
      const Bytes nextInput = Hex::toBytes("0x05");
      EncodedCallMessage next(owner, target, nextGas, uint256_t(0), nextInput);
      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(7);
        return Bytes{0xbb};
      };

      const Bytes nextReturned = tracer.onMessage(std::move(next));
      REQUIRE(nextReturned == Bytes{0xbb});

      const trace::Call& fresh = tracer.getCallTrace();
      REQUIRE(fresh.status == trace::CallStatus::SUCCEEDED);
      REQUIRE(fresh.to == target);
      REQUIRE(fresh.gas == 300);
      REQUIRE(fresh.gasUsed == 7);
      REQUIRE(fresh.calls.empty());
    }

    SECTION("Creation records type, sender, payload, address and gas") {
      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      const Bytes code = Hex::toBytes("0x600160005260206000f3");
      Gas createGas(500);
      EncodedCreateMessage create(owner, createGas, uint256_t(0), code);
      tracer.handler().onCreate = [&](EncodedCreateMessage& msg) {
        msg.gas().use(11);
        return createdAddress;
      };

      const Address created = tracer.onMessage(std::move(create));
      REQUIRE(created == createdAddress);
      REQUIRE(tracer.hasCallTrace());

      const trace::Call& createTrace = tracer.getCallTrace();
      REQUIRE(createTrace.status == trace::CallStatus::SUCCEEDED);
      // Frozen CALL/STATICCALL/DELEGATECALL are 0/1/2; CREATE is appended at 3.
      REQUIRE(static_cast<int>(createTrace.type) == 3);
      REQUIRE(createTrace.from == owner);
      REQUIRE(createTrace.to == createdAddress);
      REQUIRE(createTrace.gas == 500);
      REQUIRE(createTrace.gasUsed == 11);
      REQUIRE(createTrace.input == code);
      REQUIRE(createTrace.calls.empty());
      REQUIRE(createTrace.toJson()["type"] == "CREATE");

      Gas create2Gas(600);
      Hash salt;
      EncodedSaltCreateMessage create2(owner, create2Gas, uint256_t(0), code, salt);
      tracer.handler().onCreate2 = [&](EncodedSaltCreateMessage& msg) {
        msg.gas().use(13);
        return createdAddress;
      };

      const Address created2 = tracer.onMessage(std::move(create2));
      REQUIRE(created2 == createdAddress);

      const trace::Call& create2Trace = tracer.getCallTrace();
      REQUIRE(create2Trace.status == trace::CallStatus::SUCCEEDED);
      REQUIRE(static_cast<int>(create2Trace.type) == 4);
      REQUIRE(create2Trace.from == owner);
      REQUIRE(create2Trace.to == createdAddress);
      REQUIRE(create2Trace.gas == 600);
      REQUIRE(create2Trace.gasUsed == 13);
      REQUIRE(create2Trace.input == code);
      REQUIRE(create2Trace.calls.empty());
      REQUIRE(create2Trace.toJson()["type"] == "CREATE2");
    }

    SECTION("Failed creation has no invented destination") {
      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      const Bytes code = Hex::toBytes("0x600160005260206000f3");
      Gas createGas(700);
      EncodedCreateMessage create(owner, createGas, uint256_t(0), code);
      tracer.handler().onCreate = [&](EncodedCreateMessage& msg) -> Address {
        msg.gas().use(17);
        throw std::runtime_error("create boom");
      };

      REQUIRE_THROWS_AS(tracer.onMessage(std::move(create)), std::runtime_error);
      REQUIRE(tracer.hasCallTrace());

      const trace::Call& failed = tracer.getCallTrace();
      REQUIRE(failed.status == trace::CallStatus::EXECUTION_REVERTED);
      REQUIRE(static_cast<int>(failed.type) == 3);
      REQUIRE(failed.from == owner);
      REQUIRE(failed.to == Address{});
      REQUIRE(failed.gas == 700);
      REQUIRE(failed.gasUsed == 17);
      REQUIRE(failed.input == code);
    }

    SECTION("Packed native creation records descriptor and created address") {
      // Native (C++) creation has no EVM code bytes and no method field: the
      // packed message carries only constructor arguments. The tracer must
      // still emit a distinguishable CREATE frame with the created address on
      // success and the ABI-encoded arguments as its justified descriptor.
      struct PackedCreateArgs
        : BaseMessage<FromField, GasField, ValueField, ArgsField<uint256_t>> {
        using BaseMessage<FromField, GasField, ValueField, ArgsField<uint256_t>>::BaseMessage;
      };

      struct PackedCreateHandler {
        std::function<Address(PackedCreateArgs&)> onCreate;
        Address onMessage(PackedCreateArgs msg) { return onCreate(msg); }
      };

      PackedCreateHandler handler;
      CallTracer<PackedCreateHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas createGas(400);
      PackedCreateArgs create(owner, createGas, uint256_t(0), uint256_t(42));
      tracer.handler().onCreate = [&](PackedCreateArgs& msg) {
        msg.gas().use(9);
        return createdAddress;
      };

      const Address created = tracer.onMessage(std::move(create));
      REQUIRE(created == createdAddress);
      REQUIRE(tracer.hasCallTrace());

      const trace::Call& packedTrace = tracer.getCallTrace();
      REQUIRE(packedTrace.status == trace::CallStatus::SUCCEEDED);
      REQUIRE(static_cast<int>(packedTrace.type) == 3);
      REQUIRE(packedTrace.from == owner);
      REQUIRE(packedTrace.to == createdAddress);
      REQUIRE(packedTrace.gas == 400);
      REQUIRE(packedTrace.gasUsed == 9);
      REQUIRE(packedTrace.calls.empty());
      REQUIRE(packedTrace.toJson()["type"] == "CREATE");

      Bytes expectedArgs(32, 0x00);
      expectedArgs[31] = 0x2a;
      REQUIRE(packedTrace.input == expectedArgs);
    }

    SECTION("Void parent records gas and closes before its nonvoid child") {
      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas rootGas(800);
      Gas childGas(120);
      // The message keeps a non-owning view of its input, so the borrowed
      // bytes must outlive every traced call that reads them.
      const Bytes childInput = Hex::toBytes("0x11");
      VoidCallMessage root(owner, target, rootGas, uint256_t(0));
      EncodedCallMessage child(owner, childTarget, childGas, uint256_t(0), childInput);

      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(6);
        return Bytes{0x01};
      };
      tracer.handler().onVoidCall = [&](VoidCallMessage& msg) {
        msg.gas().use(4);
        tracer.onMessage(std::move(child));
      };

      tracer.onMessage(std::move(root));

      const trace::Call& rootTrace = tracer.getCallTrace();
      REQUIRE(rootTrace.type == trace::CallType::CALL);
      REQUIRE(rootTrace.status == trace::CallStatus::SUCCEEDED);
      REQUIRE(rootTrace.to == target);
      REQUIRE(rootTrace.gas == 800);
      // The void parent consumed 4 and must still be completed even though it
      // has no result value; the nonvoid child consumed 6 at depth one.
      REQUIRE(rootTrace.gasUsed == 4);
      REQUIRE(rootTrace.calls.size() == 1);
      REQUIRE(rootTrace.calls[0].gasUsed == 6);
      REQUIRE(rootTrace.calls[0].to == childTarget);
    }

    SECTION("A void sibling does not capture the following nonvoid sibling") {
      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas rootGas(900);
      Gas voidGas(100);
      Gas callGas(150);
      const Bytes secondInput = Hex::toBytes("0x22");
      const Bytes rootInput = Hex::toBytes("0x33");
      VoidCallMessage first(owner, childTarget, voidGas, uint256_t(0));
      EncodedCallMessage second(owner, childTarget, callGas, uint256_t(0), secondInput);
      EncodedCallMessage root(owner, target, rootGas, uint256_t(0), rootInput);

      tracer.handler().onVoidCall = [&](VoidCallMessage& msg) { msg.gas().use(3); };
      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(5);
        if (Bytes(msg.input()) == rootInput) {
          tracer.onMessage(std::move(first));
          tracer.onMessage(std::move(second));
          return Bytes{0x02};
        }
        return Bytes{0x03};
      };

      tracer.onMessage(std::move(root));

      const trace::Call& rootTrace = tracer.getCallTrace();
      REQUIRE(rootTrace.gasUsed == 5);
      // The void sibling must be closed before the nonvoid sibling is pushed,
      // so both are depth-one children of the root.
      REQUIRE(rootTrace.calls.size() == 2);
      REQUIRE(rootTrace.calls[0].gasUsed == 3);
      REQUIRE(rootTrace.calls[0].calls.empty());
      REQUIRE(rootTrace.calls[1].gasUsed == 5);
      REQUIRE(rootTrace.calls[1].to == childTarget);
      REQUIRE(rootTrace.calls[1].calls.empty());
    }

    SECTION("Non-std unwind closes the frame and preserves the exception") {
      struct NonStdFailure {};

      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas rootGas(700);
      const Bytes rootInput = Hex::toBytes("0x44");
      EncodedCallMessage root(owner, target, rootGas, uint256_t(0), rootInput);
      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(5);
        throw NonStdFailure{};
      };

      REQUIRE_THROWS_AS(tracer.onMessage(std::move(root)), NonStdFailure);

      const trace::Call& failed = tracer.getCallTrace();
      REQUIRE(failed.status == trace::CallStatus::EXECUTION_REVERTED);
      REQUIRE(failed.gasUsed == 5);
      REQUIRE(failed.calls.empty());

      // The unwind must leave no stale stack frame: the next top-level call
      // becomes a fresh root rather than a child of the failed frame.
      Gas nextGas(300);
      const Bytes nextInput = Hex::toBytes("0x55");
      EncodedCallMessage next(owner, target, nextGas, uint256_t(0), nextInput);
      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(7);
        return Bytes{0x04};
      };
      REQUIRE(tracer.onMessage(std::move(next)) == Bytes{0x04});
      const trace::Call& fresh = tracer.getCallTrace();
      REQUIRE(fresh.gas == 300);
      REQUIRE(fresh.gasUsed == 7);
      REQUIRE(fresh.calls.empty());
    }

    SECTION("Tracing disabled and enabled observe the same handler execution") {
      auto run = [&](IndexingMode mode) {
        ScriptedHandler handler;
        CallTracer<ScriptedHandler> tracer(handler, mode);
        std::vector<Bytes> observed;
        tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
          observed.emplace_back(Bytes(msg.input()));
          msg.gas().use(9);
          return Bytes{0x7f};
        };

        Gas gas(500);
        const Bytes msgInput = Hex::toBytes("0x66");
        EncodedCallMessage msg(owner, target, gas, uint256_t(3), msgInput);
        const Bytes returned = tracer.onMessage(std::move(msg));

        if (mode == IndexingMode::RPC_TRACE) {
          REQUIRE(tracer.hasCallTrace());
          REQUIRE(tracer.getCallTrace().input == msgInput);
          REQUIRE(tracer.getCallTrace().gasUsed == 9);
        } else {
          REQUIRE(!tracer.hasCallTrace());
        }
        REQUIRE(observed.size() == 1);
        return std::make_pair(observed, returned);
      };

      const auto traced = run(IndexingMode::RPC_TRACE);
      const auto untraced = run(IndexingMode::DISABLED);
      // The diagnostic wrapper must not alter the message, gas accounting or
      // return value visible to the wrapped handler.
      REQUIRE(traced == untraced);
    }

    SECTION("Legacy call types and the ten-field trace record stay compatible") {
      trace::Call legacy{};
      legacy.type = trace::CallType::CALL;
      legacy.status = trace::CallStatus::SUCCEEDED;
      legacy.from = owner;
      legacy.to = target;
      legacy.value = FixedBytes<32>(UintConv::uint256ToBytes(uint256_t(0)));
      legacy.gas = 21000;
      legacy.gasUsed = 21000;
      legacy.input = Hex::toBytes("0xaabb");
      legacy.output = Bytes{};

      // Historical enum values 0/1/2 and their wire names are frozen.
      REQUIRE(static_cast<int>(trace::CallType::CALL) == 0);
      REQUIRE(static_cast<int>(trace::CallType::STATICCALL) == 1);
      REQUIRE(static_cast<int>(trace::CallType::DELEGATECALL) == 2);
      REQUIRE(legacy.toJson()["type"] == "CALL");
      legacy.type = trace::CallType::STATICCALL;
      REQUIRE(legacy.toJson()["type"] == "STATICCALL");
      legacy.type = trace::CallType::DELEGATECALL;
      REQUIRE(legacy.toJson()["type"] == "DELEGATECALL");
      legacy.type = trace::CallType::CALL;

      trace::Call nested{};
      nested.type = trace::CallType::STATICCALL;
      nested.status = trace::CallStatus::SUCCEEDED;
      nested.from = target;
      nested.to = childTarget;
      nested.value = FixedBytes<32>(UintConv::uint256ToBytes(uint256_t(0)));
      nested.gas = 100;
      nested.gasUsed = 10;
      nested.input = Hex::toBytes("0xcc");
      legacy.calls.push_back(nested);

      // Round-trip the stored ten-field record through the same zpp_bits codec
      // used for persistence and confirm the historical shape is unchanged.
      std::vector<std::byte> blob;
      zpp::bits::out out(blob);
      out(legacy).or_throw();

      trace::Call decoded{};
      zpp::bits::in in(blob);
      in(decoded).or_throw();

      REQUIRE(decoded.type == legacy.type);
      REQUIRE(decoded.status == legacy.status);
      REQUIRE(decoded.from == legacy.from);
      REQUIRE(decoded.to == legacy.to);
      REQUIRE(decoded.gas == legacy.gas);
      REQUIRE(decoded.gasUsed == legacy.gasUsed);
      REQUIRE(decoded.input == legacy.input);
      REQUIRE(decoded.output == legacy.output);
      REQUIRE(decoded.calls.size() == 1);
      REQUIRE(decoded.calls[0].type == trace::CallType::STATICCALL);
      REQUIRE(decoded.calls[0].to == childTarget);
    }

    SECTION("Nonrecoverable allocation failure is not swallowed") {
      ScriptedHandler handler;
      CallTracer<ScriptedHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas rootGas(600);
      const Bytes rootInput = Hex::toBytes("0x77");
      EncodedCallMessage root(owner, target, rootGas, uint256_t(0), rootInput);
      tracer.handler().onCall = [&](EncodedCallMessage& msg) -> Bytes {
        msg.gas().use(5);
        throw std::bad_alloc{};
      };

      REQUIRE_THROWS_AS(tracer.onMessage(std::move(root)), std::bad_alloc);

      const trace::Call& failed = tracer.getCallTrace();
      REQUIRE(failed.status == trace::CallStatus::EXECUTION_REVERTED);
      REQUIRE(failed.gasUsed == 5);
      REQUIRE(failed.calls.empty());
    }

    SECTION("Diagnostic output encoding failure never rewrites a success") {
      EncodingFailureHandler handler;
      CallTracer<EncodingFailureHandler> tracer(handler, IndexingMode::RPC_TRACE);

      Gas rootGas(400);
      EncodingFailureMessage msg(owner, target, rootGas, uint256_t(0));

      bool handlerRan = false;
      tracer.handler().onEncodingFailure = [&](EncodingFailureMessage& m) {
        handlerRan = true;
        m.gas().use(5);
        return CallTracerEncodingFailureResult{uint256_t(7)};
      };

      // The handler succeeded, so the call must return its value even though
      // the diagnostic ABI encoding of that value throws.
      const CallTracerEncodingFailureResult returned = tracer.onMessage(std::move(msg));

      REQUIRE(handlerRan);
      REQUIRE(returned.value == 7);

      const trace::Call& callTrace = tracer.getCallTrace();
      REQUIRE(callTrace.status == trace::CallStatus::SUCCEEDED);
      REQUIRE(callTrace.type == trace::CallType::CALL);
      REQUIRE(callTrace.from == owner);
      REQUIRE(callTrace.to == target);
      REQUIRE(callTrace.gas == 400);
      REQUIRE(callTrace.gasUsed == 5);
      // A failed diagnostic encoding leaves the output empty instead of
      // fabricating a payload, and never downgrades the recorded status.
      REQUIRE(callTrace.output == Bytes());
      REQUIRE(callTrace.calls.empty());

      // Nonrecoverable allocation failure in the same diagnostic path is
      // classified separately: it propagates as std::bad_alloc rather than
      // being contained like a recoverable encoding error.
      Gas allocGas(500);
      AllocationFailureMessage allocMsg(owner, target, allocGas, uint256_t(0));
      bool allocHandlerRan = false;
      tracer.handler().onAllocationFailure = [&](AllocationFailureMessage& m) {
        allocHandlerRan = true;
        m.gas().use(6);
        return CallTracerAllocationFailureResult{uint256_t(9)};
      };

      REQUIRE_THROWS_AS(tracer.onMessage(std::move(allocMsg)), std::bad_alloc);
      REQUIRE(allocHandlerRan);

      // The frame must still unwind exactly once: the next top-level call is a
      // fresh root rather than a child of the unwound allocation failure.
      Gas nextGas(600);
      EncodingFailureMessage next(owner, target, nextGas, uint256_t(0));
      tracer.handler().onEncodingFailure = [&](EncodingFailureMessage& m) {
        m.gas().use(2);
        return CallTracerEncodingFailureResult{uint256_t(11)};
      };

      const CallTracerEncodingFailureResult fresh = tracer.onMessage(std::move(next));
      REQUIRE(fresh.value == 11);

      const trace::Call& freshTrace = tracer.getCallTrace();
      REQUIRE(freshTrace.status == trace::CallStatus::SUCCEEDED);
      REQUIRE(freshTrace.gas == 600);
      REQUIRE(freshTrace.gasUsed == 2);
      REQUIRE(freshTrace.calls.empty());
    }

    SECTION("RPC_TRACE and DISABLED indexing commit the same canonical state") {
      // Everything observable after execution except the persisted trace must
      // be identical whether trace indexing is enabled or disabled.
      struct Snapshot {
        Address contractAddress;
        Address erc20Address;
        uint256_t ownerBalance;
        uint256_t contractBalance;
        uint64_t ownerNonce;
        uint256_t viewSum;
        uint256_t allowance;
        uint64_t height;
        bool receiptsAvailable;
        uint64_t addGasUsed;
        bool addSucceeded;
        uint64_t depositGasUsed;
        bool depositSucceeded;
        uint64_t approveGasUsed;
        bool approveSucceeded;
        uint256_t balanceAfterAdd;
        uint256_t balanceAfterDeposit;
        uint256_t balanceAfterApprove;
        std::vector<Hash> eventTopics;
        std::vector<Bytes> eventData;
        bool tracePresent;
      };

      auto run = [](const std::string& name, bool bench) -> Snapshot {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(name, {}, nullptr, "", bench);
        Snapshot snap{};

        snap.contractAddress = sdk.deployBytecode(testBytecode);
        const Address bankAddress = sdk.deployBytecode(bankBytecode);
        snap.erc20Address = sdk.deployContract<ERC20>(
          std::string("TestToken"), std::string("TST"), uint8_t(18), uint256_t("1000000000000000000")
        );

        const Hash addTx = sdk.callFunction(snap.contractAddress, &TestWrapper::add, uint256_t(33));
        snap.balanceAfterAdd = sdk.getNativeBalance(sdk.getChainOwnerAccount().address);
        const Hash bankDepositTx = sdk.callFunction(bankAddress, &BankWrapper::deposit, uint256_t(500));
        snap.balanceAfterDeposit = sdk.getNativeBalance(sdk.getChainOwnerAccount().address);
        const Hash approveTx = sdk.callFunction(
          snap.erc20Address, &ERC20::approve, sdk.getChainOwnerAccount().address, uint256_t(77)
        );
        snap.balanceAfterApprove = sdk.getNativeBalance(sdk.getChainOwnerAccount().address);

        snap.viewSum = sdk.callViewFunction(snap.contractAddress, &TestWrapper::sum);
        snap.allowance = sdk.callViewFunction(
          snap.erc20Address, &ERC20::allowance,
          sdk.getChainOwnerAccount().address, sdk.getChainOwnerAccount().address
        );
        snap.ownerBalance = sdk.getNativeBalance(sdk.getChainOwnerAccount().address);
        snap.contractBalance = sdk.getNativeBalance(snap.contractAddress);
        snap.ownerNonce = sdk.getNativeNonce(sdk.getChainOwnerAccount().address);
        snap.height = sdk.getState().getHeight();

        // Receipt rows are persisted only when indexing is enabled. Capture them
        // when present so the test can both validate RPC_TRACE receipts and
        // demonstrate that DISABLED mode has no receipt rows; per-transaction
        // balances below remain the canonical gas-charge observable in both.
        const auto addReceipt = sdk.getStorage().getTxAdditionalData(addTx);
        const auto depositReceipt = sdk.getStorage().getTxAdditionalData(bankDepositTx);
        const auto approveReceipt = sdk.getStorage().getTxAdditionalData(approveTx);
        snap.receiptsAvailable =
          addReceipt.has_value() && depositReceipt.has_value() && approveReceipt.has_value();
        if (snap.receiptsAvailable) {
          snap.addGasUsed = addReceipt->gasUsed;
          snap.addSucceeded = addReceipt->succeeded;
          snap.depositGasUsed = depositReceipt->gasUsed;
          snap.depositSucceeded = depositReceipt->succeeded;
          snap.approveGasUsed = approveReceipt->gasUsed;
          snap.approveSucceeded = approveReceipt->succeeded;
        }

        // The by-hash log lookup resolves the block hash through the block/tx
        // index, which DISABLED mode intentionally does not build, so read the
        // log rows through the block-number range instead and keep only the
        // rows emitted by this transaction. This stream is only asserted for
        // the RPC_TRACE environment; canonical execution parity is checked via
        // state reads that do not depend on indexing availability.
        const uint64_t tip = sdk.getState().getHeight();
        for (const auto& event : sdk.getEvents(0, tip, snap.erc20Address, {})) {
          if (event.getTxHash() != approveTx) continue;
          const std::vector<Hash>& topics = event.getTopics();
          snap.eventTopics.insert(snap.eventTopics.end(), topics.begin(), topics.end());
          snap.eventData.push_back(event.getData());
        }

        snap.tracePresent = sdk.getStorage().getCallTrace(addTx).has_value();
        return snap;
      };

      const Snapshot traced = run("TestIndexingModeRpcTrace", false);
      const Snapshot disabled = run("TestIndexingModeDisabled", true);

      // Deterministic deployment and committed canonical state.
      REQUIRE(traced.contractAddress == disabled.contractAddress);
      REQUIRE(traced.erc20Address == disabled.erc20Address);
      REQUIRE(traced.ownerBalance == disabled.ownerBalance);
      REQUIRE(traced.contractBalance == disabled.contractBalance);
      REQUIRE(traced.ownerNonce == disabled.ownerNonce);
      REQUIRE(traced.viewSum == disabled.viewSum);

      // RPC_TRACE persists receipt rows while DISABLED mode intentionally does
      // not. Validate receipt status/gas where they exist, demonstrate their
      // absence in DISABLED mode, and compare the canonical per-transaction gas
      // charge through owner balances, which are updated in both modes.
      REQUIRE(traced.receiptsAvailable);
      REQUIRE_FALSE(disabled.receiptsAvailable);
      REQUIRE(traced.addSucceeded);
      REQUIRE(traced.depositSucceeded);
      REQUIRE(traced.approveSucceeded);
      REQUIRE(traced.addGasUsed > 0);
      REQUIRE(traced.depositGasUsed > 0);
      REQUIRE(traced.approveGasUsed > 0);
      REQUIRE(traced.balanceAfterAdd == disabled.balanceAfterAdd);
      REQUIRE(traced.balanceAfterDeposit == disabled.balanceAfterDeposit);
      REQUIRE(traced.balanceAfterApprove == disabled.balanceAfterApprove);
      // Block height is a consensus artifact, not canonical execution state:
      // each environment mines its own CometBFT blocks and advanceChain() can
      // include extra empty blocks, so identical transaction sequences may
      // legitimately land at different heights. Require only that both runs
      // advanced past genesis; the deterministic state is compared above.
      REQUIRE(traced.height >= 6);
      REQUIRE(disabled.height >= 6);

      // The approve() call's canonical effect is observable through the view
      // path in every indexing mode. Event rows themselves are only guaranteed
      // to be queryable when the block/tx indexes exist, so the log stream is
      // validated on the RPC_TRACE environment instead of being compared
      // across indexing modes.
      REQUIRE(traced.allowance == disabled.allowance);

      // Non-vacuous: the compared values must reflect the executed workload.
      REQUIRE(traced.viewSum == 33);
      REQUIRE(traced.contractBalance == 0);
      REQUIRE(traced.allowance == 77);
      REQUIRE(traced.addSucceeded);
      REQUIRE(traced.depositSucceeded);
      REQUIRE(traced.approveSucceeded);
      REQUIRE(traced.addGasUsed > 0);
      REQUIRE(traced.depositGasUsed > 0);
      REQUIRE(traced.approveGasUsed > 0);
      REQUIRE(!traced.eventTopics.empty());
      REQUIRE(!traced.eventData.empty());

      // Only the persisted diagnostic trace may differ between the two modes.
      REQUIRE(traced.tracePresent);
      REQUIRE_FALSE(disabled.tracePresent);
    }
  }
}

// ---------------------------------------------------------------------------
// Regression oracle for trace failures in the ContractHost destructor.
//
// ContractHost's destructor is implicitly noexcept. When trace persistence
// fails (blocksDb put error), the unpatched code lets the exception escape,
// which calls std::terminate and aborts the process. The fix must contain
// and classify the failure, leave no trace row behind, and keep a normal trace
// write/read working.
//
// The armed destructor observation runs in an isolated child process: a fresh
// exec of this same test binary with the dedicated probe tag below. On the
// unpatched baseline the child dies from std::terminate; with the fix it
// exits 0 and prints the explicit "NOT persisted" classification. The parent
// therefore observes the real targeted destructor failure without aborting the
// Catch2 reporter, so exactly one complete JUnit document is written. The
// normal-trace and historical-record decode controls run in-process in the
// parent and pass on both baseline and final.
// ---------------------------------------------------------------------------
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
namespace trace_destructor_failure {

  trace::Call controlTrace(const Address& from) {
    trace::Call call{};
    call.type = trace::CallType::CALL;
    call.status = trace::CallStatus::SUCCEEDED;
    call.from = from;
    call.to = from;
    call.gas = 1234;
    call.gasUsed = 567;
    return call;
  }

  struct OfflineChain : Blockchain {
    explicit OfflineChain(const std::string& path)
      : Blockchain(SDKTestSuite::getOptionsForTest(path), "trace-destructor-failure") {}
    Storage& testStorage() { return this->storage(); }
  };

  struct ProbeResult {
    int status = -1;
    std::string output;
  };

  /// Run the destructor-failure probe in a fresh exec of this test binary and
  /// capture its combined stdout/stderr.
  ProbeResult runIsolatedDestructorProbe() {
    const std::filesystem::path exePath = std::filesystem::read_symlink("/proc/self/exe");
    const std::string logDir =
      SDKTestSuite::createTestDumpPath("TraceDestructorFailureProbe");
    const std::string logPath = logDir + "/probe.log";

    const pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      const int fd = open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (fd >= 0) {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > STDERR_FILENO) close(fd);
      }
      execl(exePath.c_str(), exePath.c_str(),
            "[trace-destructor-failure-probe]", static_cast<char*>(nullptr));
      _exit(127);
    }

    int status = 0;
    pid_t waited = -1;
    do {
      waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);

    ProbeResult result;
    result.status = status;
    if (waited == pid) {
      std::ifstream in(logPath);
      result.output.assign(std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>());
    }
    return result;
  }

  /// Exercise the real ContractHost destructor path with no injected failure.
  void exerciseContractHostDestructor(
      Storage& storage, const Address& sender, const Hash& txHash) {
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(txHash)
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();

    ContractHost host(nullptr, storage, Hash{}, context);
    Gas gas(1'000'000);
    const Bytes empty;
    EncodedCallMessage msg(sender, sender, gas, uint256_t(0), empty);
    try {
      (void)host.execute(std::move(msg));
    } catch (...) {
      // A dispatch failure still leaves a recorded root frame; the destructor
      // must persist it either way.
    }
  }

}

TEST_CASE("ContractHost trace persistence failure does not terminate",
          "[trace-destructor-failure]") {
  using namespace trace_destructor_failure;

  const Address sender = Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
  const Hash txHash{};

  // (1) Positive control: the real ContractHost destructor persists a normal
  // root frame, and the unchanged reader returns it. Passes on both baseline
  // and final.
  {
    const std::string root =
      SDKTestSuite::createTestDumpPath("TraceDestructorFailureControl");
    OfflineChain chain(root);
    Storage& storage = chain.testStorage();
    REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

    exerciseContractHostDestructor(storage, sender, txHash);

    const std::optional<trace::Call> stored = storage.getCallTrace(txHash);
    REQUIRE(stored.has_value());
    CHECK(stored->type == trace::CallType::CALL);
    CHECK(stored->from == sender);
    CHECK(stored->to == sender);
    CHECK(stored->calls.empty());
  }

  // (2) Control: a record encoded with the existing zpp_bits layout still
  // decodes through the unchanged getCallTrace reader. Deliberately observed
  // before the armed probe so it is exercised on both baseline and final.
  {
    const std::string root =
      SDKTestSuite::createTestDumpPath("TraceDestructorFailureHistorical");
    OfflineChain chain(root);
    Storage& storage = chain.testStorage();
    REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

    const Hash historicalHash =
      Hash(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000c2"));
    trace::Call historical = controlTrace(sender);
    historical.gas = 4242;
    historical.gasUsed = 4243;
    Bytes historicalBlob;
    zpp::bits::out hout(historicalBlob);
    hout(historical).or_throw();
    storage.blocksDb_.put(historicalHash, historicalBlob, DBPrefix::txToCallTrace);
    const std::optional<trace::Call> decoded = storage.getCallTrace(historicalHash);
    REQUIRE(decoded.has_value());
    CHECK(decoded->type == trace::CallType::CALL);
    CHECK(decoded->status == trace::CallStatus::SUCCEEDED);
    CHECK(decoded->from == sender);
    CHECK(decoded->to == sender);
    CHECK(decoded->gas == 4242);
    CHECK(decoded->gasUsed == 4243);
    CHECK(decoded->calls.empty());
  }

  // (3) Armed destructor failure, isolated in a child process. Baseline dies
  // with std::terminate (so WIFEXITED is false / the exit status is nonzero);
  // the fixed code exits 0 and prints the explicit "NOT persisted" classification.
  const ProbeResult probe = runIsolatedDestructorProbe();
  INFO("isolated probe output:\n" << probe.output);
  REQUIRE(WIFEXITED(probe.status));
  CHECK(WEXITSTATUS(probe.status) == 0);
  CHECK(probe.output.find("call trace was NOT persisted") != std::string::npos);
}

// Isolated probe executed only in the child process spawned above. The first part covers an
// armed destructor trace failure during ordinary (non-unwinding) destruction;
// the second part covers the case where the destructor runs while a
// marker exception is actively unwinding. Both are targeted destructor failures
// on the unpatched baseline. The probe then checks the direct Storage boundary,
// handle reusability, and durable state.
TEST_CASE("ContractHost destructor contains armed trace failure (isolated probe)",
          "[trace-destructor-failure-probe]") {
  using namespace trace_destructor_failure;

  // Route the explicit classification to the captured stdout. The
  // unpatched baseline terminates before it can emit anything.
  Logger::setLogLevel(LogType::ERROR);
  Logger::setEchoToCout(true);

  const Address sender = Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
  const Hash unwindHash =
    Hash(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000d3"));

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDestructorFailureProbeDb");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  // Hardest case: an executed, state-changing RPC_TRACE call whose
  // canonical effect (native contract mutation plus its committed event row)
  // must survive, while the destructor's trace write is poisoned. The
  // per-handle blocksDb put failure is armed only immediately before the host
  // is destroyed, so only trace persistence can fail. Baseline reaches
  // std::terminate inside the destructor here; the fixed code must survive, keep
  // the canonical effect, and leave no durable trace.
  {
    const Address owner = Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
    const Address simpleAddress = Address(Hex::toBytes("0x00000000000000000000000000000000000000bb"));
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    accounts.emplace(simpleAddress, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
    accounts.at(simpleAddress)->contractType = ContractType::CPP;
    auto simpleContract = std::make_unique<SimpleContract>(
      std::string("before"), uint256_t(7),
      std::make_tuple(std::string("tuple"), uint256_t(11)), simpleAddress, owner, uint64_t(8080));
    auto* simplePtr = simpleContract.get();
    contracts.emplace(simpleAddress, std::move(simpleContract));
    SimpleContract::registerContract();

    const auto writeSelector = ABI::FunctorEncoder::encode<std::string>(
      ContractReflectionInterface::getFunctionName(&SimpleContract::setName));
    Bytes writeData;
    Utils::appendBytes(writeData, UintConv::uint32ToBytes(writeSelector.value));
    Utils::appendBytes(writeData, ABI::Encoder::encodeData<std::string>(std::string("after")));

    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(owner).blockHash(Hash{}).txHash(unwindHash)
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();

    auto host = std::make_unique<ContractHost>(vm.get(), storage, Hash{}, context);
    Gas gas(1'000'000);
    EncodedCallMessage msg(owner, simpleAddress, gas, uint256_t(0), View<Bytes>(writeData));
    REQUIRE_NOTHROW((void)host->execute(msg));

    // Explicit transaction outcome: the dispatch succeeded and staged its
    // canonical effect before any trace persistence is attempted.
    REQUIRE(simplePtr->getName() == "after");
    const size_t eventsBeforeDestruction = storage.events().getEvents({}, 100).size();
    const uint256_t ownerBalanceBeforeDestruction = accounts.at(owner)->balance;

    {
      DB::StatusInjection injection(
        storage.blocksDb_, "put",
        rocksdb::Status::IOError("injected-trace-write-failure"));
      host.reset(); // commits canonical state + events, then trace put fails
    }

    // Canonical/durable state survives the contained trace failure: the event
    // row was committed and the native contract mutation remains visible.
    CHECK(simplePtr->getName() == "after");
    CHECK(storage.events().getEvents({}, 100).size() == eventsBeforeDestruction + 1);
    CHECK(accounts.at(owner)->balance == ownerBalanceBeforeDestruction);
    CHECK_FALSE(storage.getCallTrace(unwindHash).has_value());
  }
  REQUIRE_FALSE(storage.getCallTrace(unwindHash).has_value());

  // The destructor is entered while another
  // exception is actively unwinding. The blocksDb put injection is armed before
  // the host is constructed, so it is still active when the host is destroyed
  // during unwinding; the unpatched destructor throws from an implicit noexcept
  // destructor while a std::runtime_error is in flight, which calls
  // std::terminate. The fix contains the trace failure and lets the original
  // marker exception be caught normally.
  const Hash unwindHash2 =
    Hash(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000d5"));
  {
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(unwindHash2)
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();

    bool markerCaught = false;
    try {
      DB::StatusInjection injection(
        storage.blocksDb_, "put",
        rocksdb::Status::IOError("injected-trace-write-failure"));
      auto host = std::make_unique<ContractHost>(vm.get(), storage, Hash{}, context);
      Gas gas(1'000'000);
      const Bytes empty;
      EncodedCallMessage msg(sender, sender, gas, uint256_t(0), empty);
      try {
        (void)host->execute(msg);
      } catch (...) {
        // The marker throw below is what must drive stack unwinding.
      }
      throw std::runtime_error("trigger-unwind");
    } catch (const std::runtime_error&) {
      markerCaught = true;
    }
    REQUIRE(markerCaught);
    REQUIRE_FALSE(storage.getCallTrace(unwindHash2).has_value());
  }

  // A canonical blocksDb write under the same per-handle injection
  // still throws instead of being silently absorbed. Only the diagnostic trace
  // boundary is best-effort; canonical persistence keeps its failure semantics.
  {
    DB::StatusInjection injection(
      storage.blocksDb_, "put",
      rocksdb::Status::IOError("injected-canonical-write-failure"));
    REQUIRE_THROWS(storage.putValidatorUpdates(1, Bytes{}));
  }

  // Direct boundary call, still isolated: the failed write is contained
  // and classified, and the same handle is not poisoned.
  const Hash failedHash =
    Hash(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000d4"));
  {
    DB::StatusInjection injection(
      storage.blocksDb_, "put",
      rocksdb::Status::IOError("injected-trace-write-failure"));
    REQUIRE_NOTHROW(storage.putCallTrace(failedHash, controlTrace(sender)));
  }
  REQUIRE_FALSE(storage.getCallTrace(failedHash).has_value());

  // The same handle stays usable for a normal write/read.
  storage.putCallTrace(unwindHash, controlTrace(sender));
  const std::optional<trace::Call> stored = storage.getCallTrace(unwindHash);
  REQUIRE(stored.has_value());
  CHECK(stored->type == trace::CallType::CALL);
  CHECK(stored->status == trace::CallStatus::SUCCEEDED);
  CHECK(stored->from == sender);
  CHECK(stored->to == sender);
  CHECK(stored->gas == 1234);
  CHECK(stored->gasUsed == 567);
  CHECK(stored->calls.empty());

  // Durable state: the failed key was never made durable and remains
  // absent after the successful write above.
  REQUIRE_FALSE(storage.getCallTrace(failedHash).has_value());
}

