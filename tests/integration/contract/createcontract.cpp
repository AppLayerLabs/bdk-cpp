/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "evmone/evmone.h"
#include "contract/common.h"
#include "contract/evmcontractexecutor.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/templates/throwtestB.h"
#include "bytes/hex.h"
#include "bytes/cast.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "utils/uintconv.h"
#include <filesystem>
#include <chrono>
#include <functional>
#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <vector>

#include "contract/templates/randomnesstest.h"
#include "contract/templates/systemcontract.h"
#include "contract/contractfactory.h"
#include "contract/contractmanager.h"

#include <algorithm>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

#include "../../sdktestsuite.hpp"

/**
 * Contract Create Another Contract Solidity Contract:
 *   // SPDX-License-Identifier: MIT
 *   pragma solidity ^0.8;
 *
 *   contract DeployedContract {
 *       uint256 public value;
 *
 *       constructor(uint256 _value) {
 *           value = _value;
 *       }
 *   }
 *
 *   contract DeployerContract {
 *       event ContractDeployed(address contractAddress);
 *       event ContractDeployedWithCreate2(address contractAddress, bytes32 salt);
 *
 *       // Deploy using the `new` keyword
 *       function deployWithNew(uint256 _value) public returns (address) {
 *           DeployedContract newContract = new DeployedContract(_value);
 *           address newContractAddress = address(newContract);
 *           emit ContractDeployed(newContractAddress);
 *           return newContractAddress;
 *       }
 *
 *       // Deploy using CREATE2 opcode
 *       function deployWithCreate2(uint256 _value, bytes32 _salt) public returns (address) {
 *           bytes memory bytecode = abi.encodePacked(type(DeployedContract).creationCode, abi.encode(_value));
 *           address newContractAddress;
 *
 *           assembly {
 *               newContractAddress := create2(0, add(bytecode, 0x20), mload(bytecode), _salt)
 *               if iszero(newContractAddress) {
 *                   revert(0, 0)
 *               }
 *           }
 *
 *           emit ContractDeployedWithCreate2(newContractAddress, _salt);
 *           return newContractAddress;
 *       }
 *
 *       // Compute the address of the contract to be deployed with CREATE2
 *       function computeCreate2Address(bytes32 _salt, uint256 _value) public view returns (address) {
 *           bytes memory bytecode = abi.encodePacked(type(DeployedContract).creationCode, abi.encode(_value));
 *           bytes32 bytecodeHash = keccak256(bytecode);
 *           return address(uint160(uint256(keccak256(abi.encodePacked(
 *               bytes1(0xff),
 *               address(this),
 *               _salt,
 *               bytecodeHash
 *           )))));
 *       }
 *   }
 */

class SolCreateContract {
  public:
    Address deployWithNew(const uint256_t& _value) { return Address(); }
    Address deployWithCreate2(const uint256_t& _value, const Hash& _salt) { return Address(); }
    Address computeCreate2Address(const Hash& _salt, const uint256_t& _value) { return Address(); }
    void static registerContract() {
      ContractReflectionInterface::registerContractMethods<
        SolCreateContract
      >(
        std::vector<std::string>{},
        std::make_tuple("deployWithNew", &SolCreateContract::deployWithNew, FunctionTypes::NonPayable, std::vector<std::string>{"_value"}),
        std::make_tuple("deployWithCreate2", &SolCreateContract::deployWithCreate2, FunctionTypes::NonPayable, std::vector<std::string>{"_value", "_salt"}),
        std::make_tuple("computeCreate2Address", &SolCreateContract::computeCreate2Address, FunctionTypes::NonPayable, std::vector<std::string>{"_salt","_value"})
      );
    }
};

TEST_CASE("Native constructor array arguments reject before construction", "[integration][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  struct ConstructorProbe {
    using ConstructorArguments = std::tuple<const Strings&>;
    Strings value;
    ConstructorProbe(const Strings& decoded, unsigned& constructions)
      : value(decoded) { ++constructions; }
  };
  const auto calldata = [](const Bytes& args) {
    Bytes input{0, 0, 0, 0}; // EVMCConv strips the four-byte create selector.
    input.insert(input.end(), args.begin(), args.end());
    return input;
  };
  const auto decode = [](const Bytes& input) {
    evmc_message message{};
    message.input_data = input.data();
    message.input_size = input.size();
    return ContractFactory::setupNewContractArgs<ConstructorProbe>(message);
  };
  const Strings expected{"A", "BC"};
  const Bytes emitted = ABI::Encoder::encodeData(expected);
  REQUIRE(emitted.size() == 7 * 32);
  unsigned constructions = 0;
  SECTION("valid source layout reaches construction") {
    const auto decoded = decode(calldata(emitted));
    const auto created = std::apply([&](const auto& value) { return ConstructorProbe(value, constructions); }, decoded);
    REQUIRE(created.value == expected);
    REQUIRE(constructions == 1);
  }
  SECTION("high structural count prevents construction") {
    Bytes malformed = emitted;
    malformed[23] = 1;
    REQUIRE_THROWS_AS(decode(calldata(malformed)), std::length_error);
    REQUIRE(constructions == 0);
  }
  SECTION("truncated element prevents construction") {
    Bytes malformed = emitted;
    malformed.resize(6 * 32 + 1);
    REQUIRE_THROWS_AS(decode(calldata(malformed)), std::length_error);
    REQUIRE(constructions == 0);
  }
}

TEST_CASE("Native constructor decoder bounds aliased vector tails", "[integration][contract][abi-budget]") {
  // SystemContract is a protocol singleton excluded from transaction
  // ContractTypes. Its vector<string> constructor is still a direct fixture
  // for the shared native constructor argument decoder.
  const auto makeMessage = [](const Bytes& args) {
    Bytes input{0, 0, 0, 0}; // EVMCConv strips the four-byte create selector.
    input.insert(input.end(), args.begin(), args.end());
    return input;
  };
  const auto decode = [](const Bytes& input) {
    evmc_message message{};
    message.input_data = input.data();
    message.input_size = input.size();
    return ContractFactory::setupNewContractArgs<SystemContract>(message);
  };
  const Bytes valid = makeMessage(ABI::Encoder::encodeData<
    std::vector<std::string>, uint64_t, uint64_t>(
      std::vector<std::string>{"validator"}, uint64_t(12), uint64_t(34)));
  const auto accepted = decode(valid);
  REQUIRE(std::get<0>(accepted) == std::vector<std::string>{"validator"});
  REQUIRE(std::get<1>(accepted) == 12);
  REQUIRE(std::get<2>(accepted) == 34);

  const auto appendWord = [](Bytes& bytes, uint64_t value) {
    const Bytes word = ABI::Encoder::encodeUint(uint256_t(value));
    bytes.insert(bytes.end(), word.begin(), word.end());
  };
  Bytes args;
  constexpr uint64_t elementCount = 128;
  constexpr uint64_t stringLength = 512;
  appendWord(args, 96); // The vector follows three argument head words.
  appendWord(args, 12);
  appendWord(args, 34);
  appendWord(args, elementCount);
  for (uint64_t i = 0; i < elementCount; ++i)
    appendWord(args, elementCount * 32); // Every element names one tail.
  appendWord(args, stringLength);
  args.insert(args.end(), stringLength, 0x41);
  REQUIRE(args.size() == 4768);
  REQUIRE_THROWS_AS(decode(makeMessage(args)), std::length_error);
}

namespace TContractRandomness {
  TEST_CASE("Contract Create Another Contract", "[integration][contract][createcontract]") {
    auto contractCreateAnotherContractBytecode = Hex::toBytes("6080604052348015600e575f80fd5b5061079d8061001c5f395ff3fe608060405234801561000f575f80fd5b506004361061003f575f3560e01c80630246c1bd1461004357806393d5252614610073578063fc858c24146100a3575b5f80fd5b61005d60048036038101906100589190610302565b6100d3565b60405161006a919061036c565b60405180910390f35b61008d600480360381019061008891906103b8565b61014d565b60405161009a919061036c565b60405180910390f35b6100bd60048036038101906100b891906103f6565b61020e565b6040516100ca919061036c565b60405180910390f35b5f80826040516100e2906102be565b6100ec9190610443565b604051809103905ff080158015610105573d5f803e3d5ffd5b5090505f8190507f8ffcdc15a283d706d38281f500270d8b5a656918f555de0913d7455e3e6bc1bf8160405161013b919061036c565b60405180910390a18092505050919050565b5f806040518060200161015f906102be565b6020820181038252601f19601f82011660405250846040516020016101849190610443565b6040516020818303038152906040526040516020016101a49291906104c8565b60405160208183030381529060405290505f838251602084015ff59050806101ca575f80fd5b7f83bd07281c54a9ab5bdb03b29af123d7033d997e633859dc80c70022d763771881856040516101fb9291906104fa565b60405180910390a1809250505092915050565b5f8060405180602001610220906102be565b6020820181038252601f19601f82011660405250836040516020016102459190610443565b6040516020818303038152906040526040516020016102659291906104c8565b60405160208183030381529060405290505f8180519060200120905060ff60f81b30868360405160200161029c94939291906105d1565b604051602081830303815290604052805190602001205f1c9250505092915050565b6101498061061f83390190565b5f80fd5b5f819050919050565b6102e1816102cf565b81146102eb575f80fd5b50565b5f813590506102fc816102d8565b92915050565b5f60208284031215610317576103166102cb565b5b5f610324848285016102ee565b91505092915050565b5f73ffffffffffffffffffffffffffffffffffffffff82169050919050565b5f6103568261032d565b9050919050565b6103668161034c565b82525050565b5f60208201905061037f5f83018461035d565b92915050565b5f819050919050565b61039781610385565b81146103a1575f80fd5b50565b5f813590506103b28161038e565b92915050565b5f80604083850312156103ce576103cd6102cb565b5b5f6103db858286016102ee565b92505060206103ec858286016103a4565b9150509250929050565b5f806040838503121561040c5761040b6102cb565b5b5f610419858286016103a4565b925050602061042a858286016102ee565b9150509250929050565b61043d816102cf565b82525050565b5f6020820190506104565f830184610434565b92915050565b5f81519050919050565b5f81905092915050565b5f5b8381101561048d578082015181840152602081019050610472565b5f8484015250505050565b5f6104a28261045c565b6104ac8185610466565b93506104bc818560208601610470565b80840191505092915050565b5f6104d38285610498565b91506104df8284610498565b91508190509392505050565b6104f481610385565b82525050565b5f60408201905061050d5f83018561035d565b61051a60208301846104eb565b9392505050565b5f7fff0000000000000000000000000000000000000000000000000000000000000082169050919050565b5f819050919050565b61056661056182610521565b61054c565b82525050565b5f8160601b9050919050565b5f6105828261056c565b9050919050565b5f61059382610578565b9050919050565b6105ab6105a68261034c565b610589565b82525050565b5f819050919050565b6105cb6105c682610385565b6105b1565b82525050565b5f6105dc8287610555565b6001820191506105ec828661059a565b6014820191506105fc82856105ba565b60208201915061060c82846105ba565b6020820191508190509594505050505056fe6080604052348015600e575f80fd5b506040516101493803806101498339818101604052810190602e9190606b565b805f81905550506091565b5f80fd5b5f819050919050565b604d81603d565b81146056575f80fd5b50565b5f815190506065816046565b92915050565b5f60208284031215607d57607c6039565b5b5f6088848285016059565b91505092915050565b60ac8061009d5f395ff3fe6080604052348015600e575f80fd5b50600436106026575f3560e01c80633fa4f24514602a575b5f80fd5b60306044565b604051603b9190605f565b60405180910390f35b5f5481565b5f819050919050565b6059816049565b82525050565b5f60208201905060705f8301846052565b9291505056fea2646970667358221220800668e87144b8625a7e59ac82528e013d51d6ed08562ba8b641f0a2e66c0f3764736f6c634300081a0033a264697066735822122057c5861494d2efb5d5f4f9c3be1a01d9bb2473e1b53e00c25866e51d52795c8c64736f6c634300081a0033");
    SECTION("EVM Create Another EVM Contract Test") {
      auto sdk = SDKTestSuite::createNewEnvironment("ContractCreateContract");
      auto createContractAddress = sdk.deployBytecode(contractCreateAnotherContractBytecode);
      Hash salt = bytes::random();
      REQUIRE(sdk.getState().getEvmContracts().size() == 1);
      REQUIRE(sdk.getNativeNonce(createContractAddress) == 1);
      sdk.callFunction(createContractAddress, &SolCreateContract::deployWithNew, uint256_t(100));
      Address newContractAddress = Address();
      // We need to actually loop the list of contracts to find the new contract address
      for (auto& contract : sdk.getState().getEvmContracts()) {
        if (contract != createContractAddress) {
          newContractAddress = contract;
          break;
        }
      }
      REQUIRE(sdk.getState().getEvmContracts().size() == 2);
      REQUIRE(newContractAddress == generateContractAddress(1, createContractAddress));
      REQUIRE(sdk.getNativeNonce(createContractAddress) == 2);
      sdk.callFunction(createContractAddress, &SolCreateContract::deployWithCreate2, uint256_t(100), salt);
      auto newContractAddressCreate2 = Address();
      // As above, we have to loop the list of contracts to find the new contract address
      for (auto& contract : sdk.getState().getEvmContracts()) {
        if (contract != createContractAddress && contract != newContractAddress) {
          newContractAddressCreate2 = contract;
          break;
        }
      }
      REQUIRE(sdk.getState().getEvmContracts().size() == 3);
      // CREATE2 derives its destination from the salt and initcode and still advances the creator nonce.
      REQUIRE(sdk.getNativeNonce(createContractAddress) == 3);
      Bytes init_code = Hex::toBytes("6080604052348015600e575f80fd5b506040516101493803806101498339818101604052810190602e9190606b565b805f81905550506091565b5f80fd5b5f819050919050565b604d81603d565b81146056575f80fd5b50565b5f815190506065816046565b92915050565b5f60208284031215607d57607c6039565b5b5f6088848285016059565b91505092915050565b60ac8061009d5f395ff3fe6080604052348015600e575f80fd5b50600436106026575f3560e01c80633fa4f24514602a575b5f80fd5b60306044565b604051603b9190605f565b60405180910390f35b5f5481565b5f819050919050565b6059816049565b82525050565b5f60208201905060705f8301846052565b9291505056fea2646970667358221220800668e87144b8625a7e59ac82528e013d51d6ed08562ba8b641f0a2e66c0f3764736f6c634300081a00330000000000000000000000000000000000000000000000000000000000000064");
      REQUIRE(newContractAddressCreate2 == generateContractAddress(createContractAddress, salt, init_code));

      // For coverage
      std::string contractCode = "6080604052348015600e575f80fd5b50600436106026575f3560e01c80633fa4f24514602a575b5f80fd5b60306044565b604051603b9190605f565b60405180910390f35b5f5481565b5f819050919050565b6059816049565b82525050565b5f60208201905060705f8301846052565b9291505056fea2646970667358221220800668e87144b8625a7e59ac82528e013d51d6ed08562ba8b641f0a2e66c0f3764736f6c634300081a0033";
      REQUIRE(Hex::fromBytes(sdk.getState().getContractCode(newContractAddress)).get() == contractCode);
      REQUIRE(Hex::fromBytes(sdk.getState().getContractCode(newContractAddressCreate2)).get() == contractCode);
      Address randAdd(bytes::hex("0x1234567890123456789012345678901234567890"));
      REQUIRE(Hex::fromBytes(sdk.getState().getContractCode(randAdd)).get() == "");
    }
  }
}

namespace {
  class ContractListProbe : public BaseContract {
   public:
    ContractListProbe(
      const std::string& name, const Address& address,
      const Address& creator, uint64_t chainId
    ) : BaseContract(name, address, creator, chainId) {}
  };

  // Build a raw 20-byte address. The final byte is explicit so probes can share
  // a long common prefix and differ only at byte 19.
  Address contractListAddress(uint8_t high, uint8_t low, uint8_t last) {
    Bytes raw(20, 0);
    raw[0] = high;
    raw[1] = low;
    raw[19] = last;
    return Address(raw);
  }

  using ContractListEntry = std::tuple<std::string, Address>;

  // Independent full-width comparator written as an explicit byte loop. It is
  // deliberately not std::lexicographical_compare so this oracle does not
  // mirror the production implementation.
  bool contractListRawLessExplicit(const Address& lhs, const Address& rhs) {
    for (std::size_t i = 0; i < 20; ++i) {
      const uint8_t left = lhs[i];
      const uint8_t right = rhs[i];
      if (left != right) return left < right;
    }
    return false;
  }

  // Deliberately wrong comparators, used only to prove the oracle rejects the
  // truncated enumerations they would produce. Never used to build an
  // expectation that is compared against observed output as if correct.
  bool contractListFirstByteLess(const Address& lhs, const Address& rhs) {
    return lhs[0] < rhs[0];
  }

  bool contractListFirstTwoBytesLess(const Address& lhs, const Address& rhs) {
    if (lhs[0] != rhs[0]) return lhs[0] < rhs[0];
    return lhs[1] < rhs[1];
  }

  Bytes contractListSelector(uint32_t selector, const Bytes& args = {}) {
    Bytes input{
      static_cast<uint8_t>((selector >> 24) & 0xFF),
      static_cast<uint8_t>((selector >> 16) & 0xFF),
      static_cast<uint8_t>((selector >> 8) & 0xFF),
      static_cast<uint8_t>(selector & 0xFF)
    };
    input.insert(input.end(), args.begin(), args.end());
    return input;
  }

  Bytes contractListView(ContractManager& manager, const Bytes& input) {
    evmc_message message{};
    message.input_data = input.data();
    message.input_size = input.size();
    return manager.ethCallView(message, nullptr);
  }

  std::vector<ContractListEntry> contractListDecode(const Bytes& output) {
    // decodeData always returns a tuple of the requested argument types, so a
    // single argument is unwrapped explicitly here.
    return std::get<0>(ABI::Decoder::decodeData<std::vector<ContractListEntry>>(output));
  }

  std::vector<Address> contractListAddressesOf(
    const std::vector<std::pair<std::string, Address>>& entries
  ) {
    std::vector<Address> addresses;
    addresses.reserve(entries.size());
    for (const auto& entry : entries) addresses.push_back(entry.second);
    return addresses;
  }

  // The single positional oracle used by both the real assertions and the
  // mutation control. It returns true only when the observed sequence is
  // exactly the expected literal, position by position, for both the name and
  // the raw address. It never sorts or consults the production comparator.
  bool contractListOracleMatches(
    const std::vector<ContractListEntry>& actual,
    const std::vector<ContractListEntry>& expectedLiteral
  ) {
    if (actual.size() != expectedLiteral.size()) return false;
    for (std::size_t i = 0; i < expectedLiteral.size(); ++i) {
      if (std::get<0>(actual[i]) != std::get<0>(expectedLiteral[i])) return false;
      if (!(std::get<1>(actual[i]) == std::get<1>(expectedLiteral[i]))) return false;
    }
    return true;
  }

  void requireExactContractList(
    const std::vector<ContractListEntry>& actual,
    const std::vector<ContractListEntry>& expectedLiteral
  ) {
    for (std::size_t i = 0; i < actual.size() && i < expectedLiteral.size(); ++i) {
      INFO("contract list position " << i);
      CHECK(std::get<0>(actual[i]) == std::get<0>(expectedLiteral[i]));
      CHECK(std::get<1>(actual[i]) == std::get<1>(expectedLiteral[i]));
    }
    REQUIRE(actual.size() == expectedLiteral.size());
    REQUIRE(contractListOracleMatches(actual, expectedLiteral));
    // Mutation control: feed a deliberately reordered copy of the *observed*
    // output through the very same positional oracle that accepted it above.
    // Rejecting this mutation proves the oracle is order-sensitive rather than
    // size- or membership-only.
    if (actual.size() > 1) {
      std::vector<ContractListEntry> mutated = actual;
      std::swap(mutated[0], mutated.back());
      INFO("mutation control: swapped first and last observed entries");
      CHECK_FALSE(contractListOracleMatches(mutated, expectedLiteral));
    }
  }

  void requireAscendingContractAddresses(const std::vector<Address>& addresses) {
    for (std::size_t i = 1; i < addresses.size(); ++i) {
      INFO("contract list position " << i);
      REQUIRE(contractListRawLessExplicit(addresses[i - 1], addresses[i]));
    }
  }
}

TEST_CASE(
  "Contract enumeration helpers return ascending raw address order",
  "[integration][contract][contract-list-determinism]"
) {
  const std::string root = SDKTestSuite::createTestDumpPath("contractListDeterminism");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const Address managerAddress = ProtocolContractAddresses.at("ContractManager");
  const Address creatorA = contractListAddress(0xA1, 0x11, 0xAA);
  const Address creatorB = contractListAddress(0xB2, 0x22, 0xBB);
  const Address creatorNone = contractListAddress(0xC3, 0x33, 0xCC);

  // Probe raw addresses are hard-coded. Names are anti-correlated with
  // raw-address order: the lowest address is "ProbeF" and the highest is
  // "ProbeA", so a name-keyed comparator produces the exact reverse of the
  // expected probe sequence. ProbeF and ProbeE share their first 19 bytes and
  // differ only at byte 19, so first-byte and first-two-byte comparators tie
  // where the full-width comparator does not.
  const Address probeFAddress = contractListAddress(0x10, 0x00, 0x01);
  const Address probeEAddress = contractListAddress(0x10, 0x00, 0x02);
  const Address probeDAddress = contractListAddress(0x10, 0x05, 0x03);
  const Address probeCAddress = contractListAddress(0x20, 0x00, 0x04);
  const Address probeBAddress = contractListAddress(0x30, 0x00, 0x05);
  const Address probeAAddress = contractListAddress(0x40, 0x00, 0x06);

  // Insertion order is deliberately descending by raw address.
  const std::vector<ContractListEntry> probesDescending{
    {"ProbeA", probeAAddress},
    {"ProbeB", probeBAddress},
    {"ProbeC", probeCAddress},
    {"ProbeD", probeDAddress},
    {"ProbeE", probeEAddress},
    {"ProbeF", probeFAddress}
  };
  // Creator membership is assigned so that creatorA owns ProbeF, ProbeD and
  // ProbeB while creatorB owns ProbeE, ProbeC and ProbeA. Membership is
  // independent of order.
  const std::vector<Address> probeCreators{
    creatorB, creatorA, creatorB, creatorA, creatorB, creatorA
  };

  // Independent hard-coded literals: ascending raw address. No production
  // comparator, test comparator or sort participates in these expectations.
  const std::vector<ContractListEntry> expectedAll{
    {"ContractManager", managerAddress},
    {"ProbeF", probeFAddress},
    {"ProbeE", probeEAddress},
    {"ProbeD", probeDAddress},
    {"ProbeC", probeCAddress},
    {"ProbeB", probeBAddress},
    {"ProbeA", probeAAddress}
  };
  const std::vector<ContractListEntry> expectedCreatorA{
    {"ProbeF", probeFAddress},
    {"ProbeD", probeDAddress},
    {"ProbeB", probeBAddress}
  };
  const std::vector<ContractListEntry> expectedCreatorB{
    {"ProbeE", probeEAddress},
    {"ProbeC", probeCAddress},
    {"ProbeA", probeAAddress}
  };
  const std::vector<ContractListEntry> expectedManagerOnly{
    {"ContractManager", managerAddress}
  };

  // Independent negative controls. These are hard-coded vectors that a wrong
  // production comparator would plausibly emit; the oracle must reject each.
  // Name order is exactly the reverse of raw-address order among the probes.
  const std::vector<ContractListEntry> nameOrdered{
    {"ContractManager", managerAddress},
    {"ProbeA", probeAAddress},
    {"ProbeB", probeBAddress},
    {"ProbeC", probeCAddress},
    {"ProbeD", probeDAddress},
    {"ProbeE", probeEAddress},
    {"ProbeF", probeFAddress}
  };
  // First-byte-only order, with ties broken by descending insertion order
  // (ProbeD, ProbeE, ProbeF all start with byte 0x10).
  const std::vector<ContractListEntry> firstByteOrdered{
    {"ContractManager", managerAddress},
    {"ProbeD", probeDAddress},
    {"ProbeE", probeEAddress},
    {"ProbeF", probeFAddress},
    {"ProbeC", probeCAddress},
    {"ProbeB", probeBAddress},
    {"ProbeA", probeAAddress}
  };
  // First-two-byte order, with the 0x10 0x00 tie broken by insertion order
  // (ProbeE was inserted before ProbeF).
  const std::vector<ContractListEntry> firstTwoBytesOrdered{
    {"ContractManager", managerAddress},
    {"ProbeE", probeEAddress},
    {"ProbeF", probeFAddress},
    {"ProbeD", probeDAddress},
    {"ProbeC", probeCAddress},
    {"ProbeB", probeBAddress},
    {"ProbeA", probeAAddress}
  };
  CHECK_FALSE(contractListOracleMatches(nameOrdered, expectedAll));
  CHECK_FALSE(contractListOracleMatches(firstByteOrdered, expectedAll));
  CHECK_FALSE(contractListOracleMatches(firstTwoBytesOrdered, expectedAll));
  // The full-width comparator distinguishes the shared-19-byte pair while the
  // truncated comparators treat it as a tie, proving the oracle's comparator
  // is not itself truncated.
  REQUIRE(contractListRawLessExplicit(probeFAddress, probeEAddress));
  REQUIRE_FALSE(contractListRawLessExplicit(probeEAddress, probeFAddress));
  CHECK_FALSE(contractListFirstByteLess(probeFAddress, probeEAddress));
  CHECK_FALSE(contractListFirstByteLess(probeEAddress, probeFAddress));
  CHECK_FALSE(contractListFirstTwoBytesLess(probeFAddress, probeEAddress));
  CHECK_FALSE(contractListFirstTwoBytesLess(probeEAddress, probeFAddress));

  const auto buildManager = [&](bool ascendingInsertion, bool includeManager, bool insertProbes = true) {
    struct Fixture {
      ContractsContainerType contracts;
      CreateContractFuncsType createContractFuncs;
      std::unique_ptr<ContractManager> detachedManager;
      ContractManager* manager = nullptr;
    };
    auto fixture = std::make_unique<Fixture>();
    if (includeManager) {
      fixture->contracts.emplace(
        managerAddress,
        std::make_unique<ContractManager>(
          fixture->contracts, fixture->createContractFuncs, options
        )
      );
      fixture->manager = dynamic_cast<ContractManager*>(
        fixture->contracts.at(managerAddress).get()
      );
    } else {
      fixture->detachedManager = std::make_unique<ContractManager>(
        fixture->contracts, fixture->createContractFuncs, options
      );
      fixture->manager = fixture->detachedManager.get();
    }
    REQUIRE(fixture->manager != nullptr);
    if (insertProbes) {
      // Vary bucket count/rehash history as well as insertion order.
      fixture->contracts.reserve(ascendingInsertion ? 1 : 64);
      std::vector<std::size_t> order(probesDescending.size());
      for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
      if (ascendingInsertion) std::reverse(order.begin(), order.end());
      for (const std::size_t index : order) {
        fixture->contracts.emplace(
          std::get<1>(probesDescending[index]),
          std::make_unique<ContractListProbe>(
            std::get<0>(probesDescending[index]), std::get<1>(probesDescending[index]),
            probeCreators[index], options.getChainID()
          )
        );
      }
    }
    return fixture;
  };

  for (const bool ascendingInsertion : {false, true}) {
    INFO("ascending insertion history: " << ascendingInsertion);
    auto fixture = buildManager(ascendingInsertion, true);

    requireExactContractList(
      contractListDecode(
        contractListView(*fixture->manager, contractListSelector(0xaa9a068f))
      ),
      expectedAll
    );

    requireExactContractList(
      contractListDecode(contractListView(
        *fixture->manager,
        contractListSelector(0x73474f5a, ABI::Encoder::encodeData(creatorA))
      )),
      expectedCreatorA
    );

    requireExactContractList(
      contractListDecode(contractListView(
        *fixture->manager,
        contractListSelector(0x73474f5a, ABI::Encoder::encodeData(creatorB))
      )),
      expectedCreatorB
    );

    requireExactContractList(
      contractListDecode(contractListView(
        *fixture->manager,
        contractListSelector(0x73474f5a, ABI::Encoder::encodeData(options.getChainOwner()))
      )),
      expectedManagerOnly
    );

    const auto noMatch = contractListDecode(contractListView(
      *fixture->manager,
      contractListSelector(0x73474f5a, ABI::Encoder::encodeData(creatorNone))
    ));
    CHECK(noMatch.empty());
  }

  {
    auto emptyFixture = buildManager(false, false, false);
    CHECK(contractListDecode(
      contractListView(*emptyFixture->manager, contractListSelector(0xaa9a068f))
    ).empty());
    CHECK(contractListDecode(contractListView(
      *emptyFixture->manager,
      contractListSelector(0x73474f5a, ABI::Encoder::encodeData(options.getChainOwner()))
    )).empty());
  }

}

// The State/EVM assertions live in their own TEST_CASE rather than a SECTION so
// that a manager-order failure cannot abort before this portion executes. This
// keeps the before/after Catch2 name sets identical (no section leaf) and lets
// the same-blob baseline fail the State/EVM order oracle independently.
TEST_CASE(
  "Contract state enumeration helpers return ascending raw address order",
  "[integration][contract][contract-list-determinism]"
) {
  const Address managerAddress = ProtocolContractAddresses.at("ContractManager");
  auto sdk = SDKTestSuite::createNewEnvironment("ContractListDeterminismState");

  // The State oracle's comparator must also be full-width: these two synthetic
  // addresses share 19 bytes and differ only at byte 19.
  const Address sharedPrefixLow = contractListAddress(0x10, 0x00, 0x01);
  const Address sharedPrefixHigh = contractListAddress(0x10, 0x00, 0x02);
  REQUIRE(contractListRawLessExplicit(sharedPrefixLow, sharedPrefixHigh));
  REQUIRE_FALSE(contractListRawLessExplicit(sharedPrefixHigh, sharedPrefixLow));
  CHECK_FALSE(contractListFirstTwoBytesLess(sharedPrefixLow, sharedPrefixHigh));
  CHECK_FALSE(contractListFirstTwoBytesLess(sharedPrefixHigh, sharedPrefixLow));

    const auto initialCpp = sdk.getState().getCppContracts();
    // The exact genesis CPP set is owned by State, not this oracle; require the
    // manager entry and a globally ascending order without assuming how many
    // other protocol contracts genesis installs.
    REQUIRE(!initialCpp.empty());
    REQUIRE(std::find(initialCpp.begin(), initialCpp.end(), std::make_pair(std::string("ContractManager"), managerAddress)) != initialCpp.end());
    requireAscendingContractAddresses(contractListAddressesOf(initialCpp));
    CHECK(sdk.getState().getEvmContracts().empty());

    std::vector<Address> deployedNative;
    for (int i = 0; i < 3; ++i)
      deployedNative.push_back(sdk.deployContract<RandomnessTest>());

    // Deploy several EVM contracts so State::getEvmContracts() is exercised
    // with a non-empty list. The accounts map insertion/rehash history here is
    // unrelated to the raw-address order asserted below.
    const Bytes evmDeployCode = Hex::toBytes("6080604052348015600e575f80fd5b506040516101493803806101498339818101604052810190602e9190606b565b805f81905550506091565b5f80fd5b5f819050919050565b604d81603d565b81146056575f80fd5b50565b5f815190506065816046565b92915050565b5f60208284031215607d57607c6039565b5b5f6088848285016059565b91505092915050565b60ac8061009d5f395ff3fe6080604052348015600e575f80fd5b50600436106026575f3560e01c80633fa4f24514602a575b5f80fd5b60306044565b604051603b9190605f565b60405180910390f35b5f5481565b5f819050919050565b6059816049565b82525050565b5f60208201905060705f8301846052565b9291505056fea2646970667358221220800668e87144b8625a7e59ac82528e013d51d6ed08562ba8b641f0a2e66c0f3764736f6c634300081a00330000000000000000000000000000000000000000000000000000000000000064");
    std::vector<Address> deployedEvm;
    for (int i = 0; i < 6; ++i)
      deployedEvm.push_back(sdk.deployBytecode(evmDeployCode));

    const auto organic = sdk.getState().getCppContracts();
    REQUIRE(organic.size() == initialCpp.size() + deployedNative.size());
    requireAscendingContractAddresses(contractListAddressesOf(organic));
    // Membership is independent from order: every pre-deployment entry survives
    // exactly once, and every organically deployed native contract appears
    // exactly once. Counting is by raw address so the oracle does not depend on
    // the name State chooses to store.
    for (const auto& entry : initialCpp)
      CHECK(std::count(organic.begin(), organic.end(), entry) == 1);
    for (const Address& deployed : deployedNative) {
      const auto matches = std::count_if(
        organic.begin(), organic.end(),
        [&deployed](const std::pair<std::string, Address>& entry) {
          return entry.second == deployed;
        });
      CHECK(matches == 1);
    }

    // EVM helper: non-empty, exact membership and ascending raw-address order.
    const auto organicEvm = sdk.getState().getEvmContracts();
    REQUIRE(organicEvm.size() == deployedEvm.size());
    requireAscendingContractAddresses(organicEvm);
    for (const Address& deployed : deployedEvm)
      CHECK(std::count(organicEvm.begin(), organicEvm.end(), deployed) == 1);
    // The expected EVM order is derived independently from the known deployed
    // set using the explicit full-width comparator, never from observed order.
    std::vector<Address> expectedEvmOrder = deployedEvm;
    std::sort(expectedEvmOrder.begin(), expectedEvmOrder.end(), contractListRawLessExplicit);
    CHECK(organicEvm == expectedEvmOrder);
    // Negative control: the reverse of the expected order must be rejected.
    std::vector<Address> reversedEvmOrder = expectedEvmOrder;
    std::reverse(reversedEvmOrder.begin(), reversedEvmOrder.end());
    CHECK_FALSE(organicEvm == reversedEvmOrder);
    // Mutation control through the same positional comparison used above.
    if (organicEvm.size() > 1) {
      std::vector<Address> mutatedEvm = organicEvm;
      std::swap(mutatedEvm[0], mutatedEvm.back());
      CHECK_FALSE(mutatedEvm == expectedEvmOrder);
    }

    const std::string snapshotPath =
      SDKTestSuite::createTestDumpPath("contractListDeterminismSnapshot");
    sdk.getState().saveSnapshot(snapshotPath);

    const std::string replayRoot =
      SDKTestSuite::createTestDumpPath("contractListDeterminismReplay");
    const Options replayOptions = SDKTestSuite::getOptionsForTest(replayRoot);
    Blockchain replay(replayOptions, replayRoot);
    replay.state().loadSnapshot(snapshotPath);
    const auto reloaded = replay.state().getCppContracts();
    REQUIRE(reloaded.size() == organic.size());
    requireAscendingContractAddresses(contractListAddressesOf(reloaded));
    // The reloaded list must be positionally identical to the organically
    // created list, not merely the same set in some arbitrary order.
    CHECK(reloaded == organic);

    // EVM helper must also survive snapshot reload in the same sorted order.
    const auto reloadedEvm = replay.state().getEvmContracts();
    REQUIRE(reloadedEvm.size() == organicEvm.size());
    requireAscendingContractAddresses(reloadedEvm);
    CHECK(reloadedEvm == expectedEvmOrder);
}

// After-only creation controls. The baseline entry translation unit stays byte-identical.
namespace TCreateExactStorageControls {
struct Fixture {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context{ExecutionContext::Builder()
    .accounts(accounts).storage(storage).contracts(contracts).evmContracts(code)
    .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(Address{})
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0))
    .build()};
  EvmContractExecutor executor{context, vm.get(), IndexingMode::RPC_TRACE};
};
}

TEST_CASE("Creation destination facts cover complete current storage and preserve membership",
          "[unit][contract][create-exact-storage-facts]") {
  using namespace TCreateExactStorageControls;
  Fixture fixture;
  const Address destination = bytes::hex("0x4100000000000000000000000000000000000001");
  const Address other = bytes::hex("0x4000000000000000000000000000000000000001");
  const Hash lowSlot(uint256_t(32));
  const Hash highSlot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash highValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000000");
  fixture.storage.emplace(StorageKeyView(other, highSlot), highValue);
  fixture.storage.emplace(StorageKeyView(destination, lowSlot), Hash{});

  auto facts = fixture.context.inspectCreationDestination(destination);
  CHECK_FALSE(facts.present);
  CHECK_FALSE(facts.collision());
  CHECK(fixture.accounts.empty());
  CHECK(fixture.storage.size() == 2);

  fixture.accounts.emplace(destination, Account(100, 0));
  const Bytes prefunded = fixture.accounts.at(destination)->serialize();
  facts = fixture.context.inspectCreationDestination(destination);
  CHECK(facts.present);
  CHECK_FALSE(facts.collision());
  CHECK(fixture.accounts.at(destination)->serialize() == prefunded);

  fixture.storage.emplace(StorageKeyView(destination, highSlot), highValue);
  facts = fixture.context.inspectCreationDestination(destination);
  CHECK(facts.storageOccupied);
  CHECK(facts.collision());
  CHECK(fixture.storage.size() == 3);

  {
    auto clear = fixture.context.checkpoint();
    fixture.context.store(destination, highSlot, Hash{});
    facts = fixture.context.inspectCreationDestination(destination);
    CHECK_FALSE(facts.storageOccupied);
    CHECK_FALSE(facts.collision());
    clear.revert();
  }
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  CHECK(fixture.storage.at(StorageKeyView(destination, highSlot)) == highValue);

  fixture.accounts.at(destination)->nonce = 1;
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->nonce = 0;
  fixture.accounts.at(destination)->code = std::make_shared<Bytes>(Bytes{0x00});
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->code.reset();
  fixture.accounts.at(destination)->contractType = ContractType::CPP;
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->contractType = ContractType::NOT_A_CONTRACT;

  fixture.context.store(destination, highSlot, Hash{});
  CHECK_FALSE(fixture.context.inspectCreationDestination(destination).collision());
  // A stale hash or an EVM type marker is not itself executable code. The
  // selected predicate is nonce, actual nonempty code, or nonzero storage.
  fixture.accounts.at(destination)->codeHash = Hash(uint256_t(9));
  fixture.accounts.at(destination)->contractType = ContractType::EVM;
  CHECK_FALSE(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->codeHash = Hash{};
  fixture.accounts.at(destination)->contractType = ContractType::NOT_A_CONTRACT;
  fixture.contracts.emplace(destination, nullptr);
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  CHECK(fixture.accounts.at(destination)->serialize() == prefunded);
}

TEST_CASE("Fresh creation may initialize a high slot after admission",
          "[unit][contract][create-exact-storage-initcode]") {
  using namespace TCreateExactStorageControls;
  Fixture fixture;
  const Address creator = bytes::hex("0x5200000000000000000000000000000000000001");
  fixture.accounts.emplace(creator, Account(1000, 3));
  const Bytes initcode{0x60, 0x01, 0x60, 0x20, 0x55, 0x60, 0x00, 0x60, 0x00, 0xf3};
  const Address destination = generateContractAddress(uint64_t(3), creator);
  Gas gas(1'000'000);
  EncodedCreateMessage msg(creator, gas, uint256_t(0), initcode);
  CHECK(fixture.executor.execute(msg) == destination);
  CHECK(fixture.accounts.contains(destination));
  CHECK(fixture.storage.at(StorageKeyView(destination, Hash(uint256_t(32)))) == Hash(uint256_t(1)));
}

TEST_CASE("Creation inspection compares all slot, address and value bytes",
          "[unit][contract][create-exact-storage-width]") {
  using namespace TCreateExactStorageControls;
  Fixture fixture;
  const Address target = bytes::hex("0x01000000000000000000000000000000000000aa");
  const Address otherFirstByte = bytes::hex("0x02000000000000000000000000000000000000aa");
  const Address otherLastByte = bytes::hex("0x01000000000000000000000000000000000000ab");
  const Hash lowSlot = bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000021");
  const Hash highSlot = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000021");
  const Hash highValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000000");
  fixture.storage.emplace(StorageKeyView(otherFirstByte, highSlot), highValue);
  fixture.storage.emplace(StorageKeyView(otherLastByte, lowSlot), highValue);
  fixture.storage.emplace(StorageKeyView(target, lowSlot), Hash{});
  for (uint64_t i = 0; i < 4096; ++i) {
    fixture.storage.emplace(StorageKeyView(otherFirstByte, Hash(uint256_t(1000 + i))), Hash(uint256_t(i + 1)));
  }
  const size_t before = fixture.storage.size();
  const size_t rowsBefore = fixture.context.debugCreationStorageRowsExamined();
  CHECK_FALSE(fixture.context.inspectCreationDestination(target).collision());
  // This standalone context has no index. The counter increment must occur
  // in the linked production implementation that actually scans the map.
  CHECK(fixture.context.debugCreationStorageRowsExamined() - rowsBefore == before);
  CHECK(fixture.storage.size() == before);
  fixture.storage.emplace(StorageKeyView(target, highSlot), highValue);
  // Repeated lookups in a larger distractor state must have the same answer;
  // no latency or constant-time claim is inferred from this bounded test.
  for (unsigned attempt = 0; attempt < 32; ++attempt)
    CHECK(fixture.context.inspectCreationDestination(target).storageOccupied);
  CHECK(fixture.context.debugCreationStorageRowsExamined() > rowsBefore + before);
  CHECK(fixture.storage.size() == before + 1);
  CHECK_FALSE(fixture.accounts.contains(target));
}

namespace TCreateExactStorageControls {
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};
}

TEST_CASE("Native factory rejects sparse destination before construction",
          "[unit][contract][create-exact-storage-native]") {
  using namespace TCreateExactStorageControls;
  ThrowTestB::registerContract();
  const std::string root = Utils::getTestDumpPath() + "/createExactStorageNative";
  std::filesystem::remove_all(root);
  OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "create-exact-storage-native");
  Fixture fixture;
  ContractHost host(fixture.vm.get(), chain.storage(), Hash{}, fixture.context);
  const Address creator = bytes::hex("0x4300000000000000000000000000000000000001");
  const Address destination = bytes::hex("0x4300000000000000000000000000000000000002");
  const Hash slot(uint256_t(65536));
  const Hash value(uint256_t(1));
  fixture.storage.emplace(StorageKeyView(destination, slot), value);
  evmc_message message{};
  message.sender = bytes::cast<evmc_address>(creator);

  CHECK_THROWS_WITH(ContractFactory::createNewContract<ThrowTestB>(
      message, destination, fixture.contracts, uint64_t(8080), &host),
    Catch::Matchers::ContainsSubstring("creation destination collides"));
  CHECK_FALSE(fixture.accounts.contains(destination));
  CHECK(fixture.storage.at(StorageKeyView(destination, slot)) == value);
  CHECK(fixture.contracts.empty());
  CHECK(fixture.context.getEvents().empty());
}

namespace TCreateExactStorageControls {
// Test-target-only contract. It writes the future CREATE destination through
// the real transaction context, so State's own snapshot writer certifies the
// row and the fresh loader must restore it without a read or prewarm.
class StorageSeedProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  inline static unsigned constructionCount = 0;

  StorageSeedProbe(const Address& self, const Address& creator, const uint64_t& chainId)
    : DynamicContract("StorageSeedProbe", self, creator, chainId) {
    ++constructionCount;
    registerContractFunctions();
  }
  StorageSeedProbe(const Address& self, const DB& db)
    : DynamicContract(self, db) { registerContractFunctions(); }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<StorageSeedProbe>(
        std::vector<std::string>{},
        std::make_tuple("seed", &StorageSeedProbe::seed, FunctionTypes::NonPayable,
          std::vector<std::string>{"destination", "slot", "value"}));
    });
  }

  void seed(const Address& destination, const Hash& slot, const Hash& value) {
    getHost()->context().store(destination, slot, value);
  }

  DBBatch dump() const override { return BaseContract::dump(); }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("seed", &StorageSeedProbe::seed,
      FunctionTypes::NonPayable, this));
  }
};

void installStorageSeedProbe() {
  StorageSeedProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "StorageSeedProbe",
    [] { StorageSeedProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<StorageSeedProbe>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<StorageSeedProbe>(address, db);
    }
  });
}

struct ManagerPretransferFrame {
  const Options options;
  OfflineChain chain;
  CreateContractFuncsType createFuncs;
  Fixture fixture;
  const Address creator = bytes::hex("0x5900000000000000000000000000000000000001");
  const Address manager = ProtocolContractAddresses.at("ContractManager");
  const Address destination = generateContractAddress(uint64_t(0), creator);
  const Hash slot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash word{uint256_t(1)};
  std::unique_ptr<ContractHost> host;

  ManagerPretransferFrame(const std::string& root, bool occupied)
    : options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, "create-exact-storage-pretransfer-edges") {
    StorageSeedProbe::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<StorageSeedProbe>>(createFuncs);
    fixture.accounts.emplace(creator, Account(5, 0));
    fixture.accounts.emplace(manager, Account(0, 1));
    fixture.accounts.at(manager)->contractType = ContractType::CPP;
    fixture.contracts.emplace(manager,
      std::make_unique<ContractManager>(fixture.contracts, createFuncs, options));
    if (occupied) fixture.storage.emplace(StorageKeyView(destination, slot), word);
    host = std::make_unique<ContractHost>(fixture.vm.get(), chain.storage(), Hash{}, fixture.context);
  }

  Bytes creationInput() const {
    const std::string signature = "createNew" +
      Utils::getRealTypeName<StorageSeedProbe>() + "Contract()";
    const Hash selector = Utils::sha3(Utils::create_view_span(signature));
    return Bytes(selector.begin(), selector.begin() + 4);
  }
};
}

TEST_CASE("Manager creation preflight preserves gas and selector boundaries",
          "[unit][contract][create-pretransfer-edges-edge]") {
  using namespace TCreateExactStorageControls;
  constexpr uint64_t initialGas = 1'000'000;
  uint256_t collisionUsed;
  uint256_t staticUsed;

  {
    ManagerPretransferFrame frame(
      SDKTestSuite::createTestDumpPath("createPretransferCollisionEdges"), true);
    REQUIRE(frame.createFuncs.size() == 1);
    const Bytes creatorBefore = frame.fixture.accounts.at(frame.creator)->serialize();
    const Bytes managerBefore = frame.fixture.accounts.at(frame.manager)->serialize();
    const unsigned constructorsBefore = StorageSeedProbe::constructionCount;
    const Bytes input = frame.creationInput();
    Gas gas(initialGas);
    EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(17), input);
    CHECK_THROWS_WITH(frame.host->execute(msg),
      Catch::Matchers::ContainsSubstring("creation destination collides"));
    collisionUsed = uint256_t(initialGas) - uint256_t(gas);
    CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == creatorBefore);
    CHECK(frame.fixture.accounts.at(frame.manager)->serialize() == managerBefore);
    CHECK_FALSE(frame.fixture.accounts.contains(frame.destination));
    CHECK(frame.fixture.storage.at(StorageKeyView(frame.destination, frame.slot)) == frame.word);
    CHECK(frame.fixture.contracts.size() == 1);
    CHECK(StorageSeedProbe::constructionCount == constructorsBefore);

    // A caught native collision still poisons the enclosing body. A later
    // manager view must not make the same host report successful execution.
    const Bytes viewInput{0xaa, 0x9a, 0x06, 0x8f};
    Gas continuedGas(initialGas);
    EncodedCallMessage continued(frame.creator, frame.manager, continuedGas,
      uint256_t(0), viewInput);
    CHECK_THROWS_WITH(frame.host->execute(continued),
      Catch::Matchers::ContainsSubstring("Reverted due to C++ call failure"));
    CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == creatorBefore);
    CHECK(frame.fixture.accounts.at(frame.manager)->serialize() == managerBefore);
    CHECK(frame.fixture.storage.at(StorageKeyView(frame.destination, frame.slot)) == frame.word);
  }

  {
    ManagerPretransferFrame frame(
      SDKTestSuite::createTestDumpPath("createPretransferStaticEdges"), true);
    const Bytes creatorBefore = frame.fixture.accounts.at(frame.creator)->serialize();
    const Bytes managerBefore = frame.fixture.accounts.at(frame.manager)->serialize();
    const Bytes input = frame.creationInput();
    Gas gas(initialGas);
    EncodedStaticCallMessage msg(frame.creator, frame.manager, gas, input);
    CHECK_THROWS_WITH(frame.host->execute(msg),
      Catch::Matchers::ContainsSubstring("Static calls trying to create a contract"));
    staticUsed = uint256_t(initialGas) - uint256_t(gas);
    // The static path reaches the ordinary manager creation charge once.
    // Equal gas use proves the collision preflight did not duplicate it.
    CHECK(collisionUsed == staticUsed);
    CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == creatorBefore);
    CHECK(frame.fixture.accounts.at(frame.manager)->serialize() == managerBefore);
    CHECK_FALSE(frame.fixture.accounts.contains(frame.destination));
    CHECK(frame.fixture.storage.at(StorageKeyView(frame.destination, frame.slot)) == frame.word);
  }

  {
    ManagerPretransferFrame frame(
      SDKTestSuite::createTestDumpPath("createPretransferUnknownEdges"), true);
    const Bytes unknownInput{0xde, 0xad, 0xbe, 0xef};
    REQUIRE(frame.createFuncs.begin()->first.value != 0xdeadbeefU);
    Gas gas(initialGas);
    EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(17), unknownInput);
    CHECK_THROWS_WITH(frame.host->execute(msg),
      Catch::Matchers::ContainsSubstring("insufficient funds"));
    CHECK(uint256_t(initialGas) - uint256_t(gas) < collisionUsed);
    CHECK(frame.fixture.accounts.at(frame.creator)->balance == uint256_t(5));
    CHECK(frame.fixture.accounts.at(frame.manager)->balance == uint256_t(0));
    CHECK_FALSE(frame.fixture.accounts.contains(frame.destination));
    CHECK(frame.fixture.storage.at(StorageKeyView(frame.destination, frame.slot)) == frame.word);
  }

  {
    ManagerPretransferFrame frame(
      SDKTestSuite::createTestDumpPath("createPretransferViewEdges"), true);
    const Bytes viewInput{0xaa, 0x9a, 0x06, 0x8f};
    Gas gas(initialGas);
    EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(0), viewInput);
    Bytes output;
    REQUIRE_NOTHROW(output = frame.host->execute(msg));
    CHECK_FALSE(output.empty());
    CHECK(frame.fixture.accounts.at(frame.creator)->balance == uint256_t(5));
    CHECK(frame.fixture.accounts.at(frame.manager)->balance == uint256_t(0));
    CHECK_FALSE(frame.fixture.accounts.contains(frame.destination));
    CHECK(frame.fixture.storage.at(StorageKeyView(frame.destination, frame.slot)) == frame.word);
  }

  {
    ManagerPretransferFrame frame(
      SDKTestSuite::createTestDumpPath("createPretransferFreshEdges"), false);
    const unsigned constructorsBefore = StorageSeedProbe::constructionCount;
    const Bytes input = frame.creationInput();
    Gas gas(initialGas);
    EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(0), input);
    REQUIRE_NOTHROW(frame.host->execute(msg));
    CHECK(frame.fixture.accounts.contains(frame.destination));
    CHECK(frame.fixture.contracts.contains(frame.destination));
    CHECK(StorageSeedProbe::constructionCount == constructorsBefore + 1);
    CHECK(frame.fixture.accounts.at(frame.creator)->balance == uint256_t(5));
    CHECK(frame.fixture.accounts.at(frame.manager)->balance == uint256_t(0));
    CHECK(frame.fixture.accounts.at(frame.destination)->balance == uint256_t(0));
  }
}

TEST_CASE("Native destination gate runs before the constructor",
          "[unit][contract][create-exact-storage-constructor]") {
  using namespace TCreateExactStorageControls;
  installStorageSeedProbe();
  const std::string root = Utils::getTestDumpPath() + "/createExactStorageConstructor";
  std::filesystem::remove_all(root);
  OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "create-exact-storage-constructor");
  Fixture fixture;
  ContractHost host(fixture.vm.get(), chain.storage(), Hash{}, fixture.context);
  const Address destination = bytes::hex("0x4400000000000000000000000000000000000001");
  const Address creator = bytes::hex("0x4400000000000000000000000000000000000002");
  const Hash slot(uint256_t(33));
  fixture.storage.emplace(StorageKeyView(destination, slot), Hash(uint256_t(1)));
  evmc_message message{};
  message.sender = bytes::cast<evmc_address>(creator);
  const unsigned before = StorageSeedProbe::constructionCount;
  CHECK_THROWS_WITH(ContractFactory::createNewContract<StorageSeedProbe>(
      message, destination, fixture.contracts, uint64_t(8080), &host),
    Catch::Matchers::ContainsSubstring("creation destination collides"));
  CHECK(StorageSeedProbe::constructionCount == before);
  CHECK_FALSE(fixture.accounts.contains(destination));
  CHECK(fixture.contracts.empty());
  CHECK(fixture.storage.at(StorageKeyView(destination, slot)) == Hash(uint256_t(1)));

  // An existing native object is independently occupied even if its Account
  // record is absent. Rejection must precede the test constructor.
  fixture.storage.clear();
  fixture.contracts.emplace(destination,
    std::make_unique<BaseContract>("ExistingNative", destination, creator, uint64_t(8080)));
  BaseContract* const occupant = fixture.contracts.at(destination).get();
  CHECK_THROWS_WITH(ContractFactory::createNewContract<StorageSeedProbe>(
      message, destination, fixture.contracts, uint64_t(8080), &host),
    Catch::Matchers::ContainsSubstring("creation destination collides"));
  CHECK(StorageSeedProbe::constructionCount == before);
  CHECK_FALSE(fixture.accounts.contains(destination));
  CHECK(fixture.contracts.size() == 1);
  CHECK(fixture.contracts.at(destination).get() == occupant);
  CHECK(fixture.storage.empty());
}

TEST_CASE("Restored sparse storage rejects a signed creation without prewarming",
          "[integration][contract][create-exact-storage-durable]") {
  using namespace TCreateExactStorageControls;
  installStorageSeedProbe();
  const std::string root = SDKTestSuite::createTestDumpPath("createExactStorageDurable");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const std::string snapshot = root + "/snapshot";
  const std::string stagedSnapshot = root + "/staged-zero-snapshot";
  const PrivKey writerKey = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000003"));
  const PrivKey creatorKey = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address writer = Secp256k1::toAddress(Secp256k1::toUPub(writerKey));
  const Address creator = Secp256k1::toAddress(Secp256k1::toUPub(creatorKey));
  const Bytes validatorPub = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  const Address destination = generateContractAddress(uint64_t(0), creator);
  const Hash slot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash value(uint256_t(1));
  Address probeAddress;
  uint64_t lastGasUsed = 0;
  constexpr uint64_t fixedPrice = 2'500'000'000ULL;

  const auto apply = [&](State& state, const PrivKey& key, const Address& from,
                         std::optional<Address> to, const Bytes& input,
                         uint64_t nonce, uint64_t height, uint256_t txValue = 0) {
    TxBlock tx(to, from, input, options.getChainID(), uint256_t(nonce),
      txValue, uint256_t(0), uint256_t(fixedPrice), uint256_t(1'000'000), key, {});
    std::vector<std::shared_ptr<TxBlock>> transactions;
    transactions.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash{}, Hash{}, 1'700'000'000'000'001ULL + height, height,
      std::move(transactions), Hash{}, Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    state.processBlock(block, succeeded, gasUsed, validatorUpdates);
    REQUIRE(succeeded.size() == 1);
    REQUIRE(gasUsed.size() == 1);
    lastGasUsed = gasUsed.front();
    // vector<bool>::front() returns a proxy tied to the local vector.
    // Materialize the receipt before the vector is destroyed.
    return bool(succeeded.front());
  };

  {
    Blockchain initial(options, root);
    initial.state().initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});
    initial.state().setBalance(writer, uint256_t(1'000'000'000'000'000'000ULL));
    initial.state().setBalance(creator, uint256_t(1'000'000'000'000'000'000ULL));

    const std::string createSignature = "createNew" +
      Utils::getRealTypeName<StorageSeedProbe>() + "Contract()";
    const Hash createHash = Utils::sha3(Utils::create_view_span(createSignature));
    const Bytes createInput(createHash.begin(), createHash.begin() + 4);
    REQUIRE(apply(initial.state(), writerKey, writer,
      ProtocolContractAddresses.at("ContractManager"), createInput, 0, 10));
    const auto native = initial.state().getCppContracts();
    const auto probe = std::find_if(native.begin(), native.end(), [](const auto& entry) {
      return entry.first == "StorageSeedProbe";
    });
    REQUIRE(probe != native.end());
    probeAddress = probe->second;

    const auto seedSelector = UintConv::uint32ToBytes(
      ABI::FunctorEncoder::encode<Address, Hash, Hash>("seed").value);
    Bytes seedInput(seedSelector.begin(), seedSelector.end());
    Utils::appendBytes(seedInput, ABI::Encoder::encodeData(destination, slot, value));
    REQUIRE(apply(initial.state(), writerKey, writer, probe->second, seedInput, 1, 11));
    CHECK(initial.state().debugStorageOccupancyMatchesMap());
    CHECK(initial.state().debugStorageOccupancyCount(destination) == 1);
    initial.state().saveSnapshot(snapshot);

    // Create a second valid, certified image through the ordinary State writer.
    // Its target row is zero, so an accidental early map/index publication would
    // change both the bytes and this address's collision decision.
    Bytes clearInput(seedSelector.begin(), seedSelector.end());
    Utils::appendBytes(clearInput, ABI::Encoder::encodeData(destination, slot, Hash{}));
    REQUIRE(apply(initial.state(), writerKey, writer, probe->second, clearInput, 2, 12));
    CHECK(initial.state().debugStorageOccupancyCount(destination) == 0);
    initial.state().saveSnapshot(stagedSnapshot);
  }

  const auto rowsBefore = DB(snapshot).getBatch(DBPrefix::vmStorage);
  REQUIRE(std::any_of(rowsBefore.begin(), rowsBefore.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(value);
  }));
  const auto stagedRows = DB(stagedSnapshot).getBatch(DBPrefix::vmStorage);
  REQUIRE(std::any_of(stagedRows.begin(), stagedRows.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(Hash{});
  }));
  CHECK(std::none_of(stagedRows.begin(), stagedRows.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(value);
  }));

  // The historical loader publishes the same complete derived view, and a
  // lifetime reset clears both halves. No current-snapshot schema is required
  // for this deliberately old-format storage-only fixture.
  const std::string oldRoot = SDKTestSuite::createTestDumpPath("createExactStorageOldLoad");
  const std::string oldPath = oldRoot + "/old-snapshot";
  {
    DB oldDb(oldPath);
    DBBatch oldWords;
    oldWords.push_back(Utils::makeBytes(bytes::join(destination, slot)),
      Utils::makeBytes(value), DBPrefix::vmStorage);
    oldDb.putBatch(oldWords);
  }
  Blockchain oldChain(SDKTestSuite::getOptionsForTest(oldRoot), oldRoot);
  oldChain.state().loadOldSnapshot(oldPath);
  CHECK(oldChain.state().debugStorageOccupancyMatchesMap());
  oldChain.state().resetState();
  CHECK(oldChain.state().debugStorageOccupancyMatchesMap());

  const std::string reloadRoot = SDKTestSuite::createTestDumpPath("createExactStorageDurableReload");
  Blockchain restored(SDKTestSuite::getOptionsForTest(reloadRoot), reloadRoot);
  restored.state().loadSnapshot(snapshot, false);
  CHECK(restored.state().debugStorageOccupancyMatchesMap());
  CHECK(restored.state().debugStorageOccupancyCount(destination) == 1);
  // The different valid image reaches staging and index construction, then
  // genesis validation rejects its SystemContract. Preserve the occupied live
  // image rather than publishing this candidate's zero target row.
  CHECK_THROWS_WITH(restored.state().loadSnapshot(stagedSnapshot, true),
    Catch::Matchers::ContainsSubstring("Invalid genesis snapshot"));
  CHECK(restored.state().debugStorageOccupancyMatchesMap());
  CHECK(restored.state().debugStorageOccupancyCount(destination) == 1);
  const std::string retainedSnapshot = reloadRoot + "/retained-after-rejection";
  restored.state().saveSnapshot(retainedSnapshot);
  const auto retainedRows = DB(retainedSnapshot).getBatch(DBPrefix::vmStorage);
  CHECK(std::equal(retainedRows.begin(), retainedRows.end(), rowsBefore.begin(), rowsBefore.end(),
    [](const DBEntry& left, const DBEntry& right) {
      return left.key == right.key && left.value == right.value;
    }));
  CHECK(restored.state().getNativeNonce(creator) == 0);
  const uint256_t creatorBalanceBefore = restored.state().getNativeBalance(creator);
  // Valid initcode returns a one-byte runtime. If admission is skipped, this
  // transaction succeeds and overwrites the storage-only destination.
  const Bytes initcode{0x60, 0x01, 0x60, 0x00, 0x53, 0x60, 0x01, 0x60, 0x00, 0xf3};
  CHECK_FALSE(apply(restored.state(), creatorKey, creator, std::nullopt, initcode, 0, 12, 17));
  CHECK(restored.state().debugStorageOccupancyMatchesMap());
  CHECK(restored.state().getNativeNonce(creator) == 1);
  CHECK(lastGasUsed > 0);
  CHECK(restored.state().getNativeBalance(creator) + uint256_t(lastGasUsed) * fixedPrice == creatorBalanceBefore);
  CHECK(restored.state().getNativeBalance(destination) == 0);
  CHECK(restored.state().debugStorageOccupancyCount(destination) == 1);

  const std::string badSnapshot = reloadRoot + "/incomplete";
  { DB badDb(badSnapshot); }
  CHECK_THROWS(restored.state().loadSnapshot(badSnapshot, false));
  CHECK(restored.state().debugStorageOccupancyMatchesMap());
  CHECK(restored.state().debugStorageOccupancyCount(destination) == 1);

  const std::string after = reloadRoot + "/after";
  restored.state().saveSnapshot(after);
  DB db(after);
  const auto accounts = db.getBatch(DBPrefix::nativeAccounts);
  CHECK(std::none_of(accounts.begin(), accounts.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(destination);
  }));
  const auto words = db.getBatch(DBPrefix::vmStorage);
  CHECK(std::any_of(words.begin(), words.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(value);
  }));

  // A committed clear retains a zero-valued row in the current storage map.
  // After another canonical snapshot/reload, that row must admit creation.
  const std::string clearRoot = SDKTestSuite::createTestDumpPath("createExactStorageDurableClear");
  Blockchain clearChain(SDKTestSuite::getOptionsForTest(clearRoot), clearRoot);
  clearChain.state().loadSnapshot(snapshot, false);
  CHECK(clearChain.state().debugStorageOccupancyMatchesMap());
  const auto seedSelector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<Address, Hash, Hash>("seed").value);
  Bytes clearInput(seedSelector.begin(), seedSelector.end());
  Utils::appendBytes(clearInput, ABI::Encoder::encodeData(destination, slot, Hash{}));
  REQUIRE(apply(clearChain.state(), writerKey, writer, probeAddress, clearInput, 2, 12));
  CHECK(clearChain.state().debugStorageOccupancyMatchesMap());
  const std::string clearSnapshot = clearRoot + "/cleared";
  clearChain.state().saveSnapshot(clearSnapshot);
  const auto zeroRows = DB(clearSnapshot).getBatch(DBPrefix::vmStorage);
  REQUIRE(std::any_of(zeroRows.begin(), zeroRows.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(Hash{});
  }));
  const std::string clearReloadRoot = SDKTestSuite::createTestDumpPath("createExactStorageClearReload");
  Blockchain clearReload(SDKTestSuite::getOptionsForTest(clearReloadRoot), clearReloadRoot);
  clearReload.state().loadSnapshot(clearSnapshot, false);
  CHECK(clearReload.state().debugStorageOccupancyMatchesMap());
  CHECK(apply(clearReload.state(), creatorKey, creator, std::nullopt, initcode, 0, 13));
  CHECK(clearReload.state().debugStorageOccupancyMatchesMap());
  const auto evmAddresses = clearReload.state().getEvmContracts();
  CHECK(std::find(evmAddresses.begin(), evmAddresses.end(), destination) != evmAddresses.end());

  // The manager is a native call recipient. Its dispatcher moves msg.value
  // before ContractFactory checks the derived address, so a collision must
  // undo that provisional transfer while retaining only the included fee.
  const std::string nativeReloadRoot =
    SDKTestSuite::createTestDumpPath("createExactStorageNativeValueReload");
  Blockchain nativeReload(SDKTestSuite::getOptionsForTest(nativeReloadRoot), nativeReloadRoot);
  nativeReload.state().loadSnapshot(snapshot, false);
  CHECK(nativeReload.state().debugStorageOccupancyMatchesMap());
  const Address manager = ProtocolContractAddresses.at("ContractManager");
  const uint256_t nativeCreatorBalanceBefore = nativeReload.state().getNativeBalance(creator);
  const uint256_t managerBalanceBefore = nativeReload.state().getNativeBalance(manager);
  const uint256_t destinationBalanceBefore = nativeReload.state().getNativeBalance(destination);
  const uint64_t nativeCreatorNonceBefore = nativeReload.state().getNativeNonce(creator);
  const unsigned constructorCountBefore = StorageSeedProbe::constructionCount;
  REQUIRE(nativeCreatorNonceBefore == 0);
  REQUIRE(destinationBalanceBefore == 0);
  const auto snapshotAccounts = DB(snapshot).getBatch(DBPrefix::nativeAccounts);
  REQUIRE(std::none_of(snapshotAccounts.begin(), snapshotAccounts.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(destination);
  }));
  const std::string nativeCreateSignature = "createNew" +
    Utils::getRealTypeName<StorageSeedProbe>() + "Contract()";
  const Hash nativeCreateHash = Utils::sha3(Utils::create_view_span(nativeCreateSignature));
  const Bytes nativeCreateInput(nativeCreateHash.begin(), nativeCreateHash.begin() + 4);
  CHECK_FALSE(apply(nativeReload.state(), creatorKey, creator, manager,
    nativeCreateInput, 0, 12, 17));
  CHECK(nativeReload.state().getNativeNonce(creator) == nativeCreatorNonceBefore + 1);
  CHECK(lastGasUsed > 0);
  CHECK(nativeReload.state().getNativeBalance(creator) + uint256_t(lastGasUsed) * fixedPrice ==
    nativeCreatorBalanceBefore);
  CHECK(nativeReload.state().getNativeBalance(manager) == managerBalanceBefore);
  CHECK(nativeReload.state().getNativeBalance(destination) == destinationBalanceBefore);
  CHECK(StorageSeedProbe::constructionCount == constructorCountBefore);
  const auto nativeAfterContracts = nativeReload.state().getCppContracts();
  CHECK(std::none_of(nativeAfterContracts.begin(), nativeAfterContracts.end(),
    [&](const auto& entry) { return entry.second == destination; }));
  const std::string nativeAfter = nativeReloadRoot + "/after";
  nativeReload.state().saveSnapshot(nativeAfter);
  const auto nativeAfterAccounts = DB(nativeAfter).getBatch(DBPrefix::nativeAccounts);
  CHECK(std::none_of(nativeAfterAccounts.begin(), nativeAfterAccounts.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(destination);
  }));
  const auto nativeAfterWords = DB(nativeAfter).getBatch(DBPrefix::vmStorage);
  CHECK(std::any_of(nativeAfterWords.begin(), nativeAfterWords.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(value);
  }));
}

TEST_CASE("Actual CREATE rejects every occupied destination combination before value publication",
          "[unit][contract][create-exact-matrix-edge]") {
  using namespace TCreateExactStorageControls;
  const Address creator = bytes::hex("0x5500000000000000000000000000000000000001");
  const Address destination = generateContractAddress(uint64_t(7), creator);
  const Hash slot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash word = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000001");
  const Bytes initcode{0x60, 0x01, 0x60, 0x00, 0x53, 0x60, 0x01, 0x60, 0x00, 0xf3};
  unsigned combinations = 0;
  for (unsigned mask = 0; mask < 32; ++mask) {
    const bool present = mask & 1;
    const bool nonce = mask & 2;
    const bool code = mask & 4;
    const bool storage = mask & 8;
    const bool native = mask & 16;
    if (!present && (nonce || code)) continue; // impossible account state
    INFO("presence/nonce/code/storage/native mask " << mask);
    Fixture fixture;
    fixture.accounts.emplace(creator, Account(1000, 7));
    if (present) {
      fixture.accounts.emplace(destination, Account(23, nonce ? 1 : 0));
      if (code) fixture.accounts.at(destination)->code = std::make_shared<Bytes>(Bytes{0x00});
    }
    if (storage) fixture.storage.emplace(StorageKeyView(destination, slot), word);
    if (native) fixture.contracts.emplace(destination, nullptr);
    const Bytes creatorBefore = fixture.accounts.at(creator)->serialize();
    const Bytes destinationBefore = present ? fixture.accounts.at(destination)->serialize() : Bytes{};
    Gas gas(1'000'000);
    const bool occupied = nonce || code || storage || native;
    // Direct executor calls do not settle a sender debit. Keep value-bearing
    // collision attempts, but use zero value for admitted creation controls.
    EncodedCreateMessage msg(creator, gas, uint256_t(occupied ? 17 : 0), initcode);
    if (occupied) {
      CHECK_THROWS_WITH(fixture.executor.execute(msg),
        Catch::Matchers::ContainsSubstring("creation destination collides"));
      CHECK(fixture.accounts.contains(destination) == present);
      if (present) CHECK(fixture.accounts.at(destination)->serialize() == destinationBefore);
      CHECK(fixture.accounts.at(creator)->serialize() == creatorBefore);
      CHECK(fixture.storage.size() == (storage ? 1 : 0));
      if (storage) CHECK(fixture.storage.at(StorageKeyView(destination, slot)) == word);
      CHECK(fixture.contracts.size() == (native ? 1 : 0));
      CHECK(fixture.code.empty());
      CHECK(fixture.context.getEvents().empty());
    } else {
      CHECK(fixture.executor.execute(msg) == destination);
      REQUIRE(fixture.accounts.contains(destination));
      CHECK(fixture.accounts.at(destination)->balance == uint256_t(present ? 23 : 0));
      CHECK(fixture.accounts.at(creator)->serialize() == creatorBefore);
    }
    ++combinations;
  }
  CHECK(combinations == 20);
}

TEST_CASE("Creation occupancy follows committed inner writes, partial clears and outer rollback",
          "[unit][contract][create-exact-rollback-edge]") {
  using namespace TCreateExactStorageControls;
  Fixture fixture;
  const Address creator = bytes::hex("0x5600000000000000000000000000000000000001");
  fixture.accounts.emplace(creator, Account(1000, 7));
  const Address destination = generateContractAddress(uint64_t(7), creator);
  const Hash first(uint256_t(33));
  const Hash second = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Bytes initcode{0x60, 0x01, 0x60, 0x00, 0x53, 0x60, 0x01, 0x60, 0x00, 0xf3};
  const Bytes creatorBefore = fixture.accounts.at(creator)->serialize();
  {
    auto outer = fixture.context.checkpoint();
    {
      auto inner = fixture.context.checkpoint();
      fixture.context.store(destination, first, Hash(uint256_t(1)));
      fixture.context.store(destination, second, Hash(uint256_t(2)));
      inner.commit();
    }
    Gas firstGas(1'000'000);
    EncodedCreateMessage firstAttempt(creator, firstGas, uint256_t(0), initcode);
    CHECK_THROWS(fixture.executor.execute(firstAttempt));
    fixture.context.store(destination, first, Hash{});
    Gas secondGas(1'000'000);
    EncodedCreateMessage secondAttempt(creator, secondGas, uint256_t(0), initcode);
    CHECK_THROWS(fixture.executor.execute(secondAttempt));
    CHECK(fixture.storage.at(StorageKeyView(destination, second)) == Hash(uint256_t(2)));
    CHECK_FALSE(fixture.accounts.contains(destination));
    CHECK(fixture.accounts.at(creator)->serialize() == creatorBefore);
    outer.revert();
  }
  CHECK(fixture.storage.empty());
  CHECK_FALSE(fixture.accounts.contains(destination));
  // EIP-1153 transient words do not make an otherwise empty destination occupied.
  fixture.context.storeTransient(destination, second, Hash(uint256_t(9)));
  CHECK(fixture.context.retrieveTransient(destination, second) == Hash(uint256_t(9)));
  CHECK_FALSE(fixture.context.inspectCreationDestination(destination).collision());
  Gas freshGas(1'000'000);
  EncodedCreateMessage fresh(creator, freshGas, uint256_t(0), initcode);
  CHECK(fixture.executor.execute(fresh) == destination);
}

TEST_CASE("Repeated value-bearing CREATE2 rejects a sparse destination among disjoint rows",
          "[unit][contract][create-exact-sparse-create2-edge]") {
  using namespace TCreateExactStorageControls;
  Fixture fixture;
  const Address creator = bytes::hex("0x5700000000000000000000000000000000000001");
  const Address unrelated = bytes::hex("0x5700000000000000000000000000000000000002");
  fixture.accounts.emplace(creator, Account(1000, 7));
  const Hash salt(uint256_t(901));
  const Bytes initcode{0x60, 0x01, 0x60, 0x00, 0x53, 0x60, 0x01, 0x60, 0x00, 0xf3};
  const Address destination = generateContractAddress(creator, salt, initcode);
  const Hash targetSlot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash targetValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000001");
  for (uint64_t i = 0; i < 4096; ++i)
    fixture.storage.emplace(StorageKeyView(unrelated, Hash(uint256_t(i))), Hash(uint256_t(i + 1)));
  fixture.storage.emplace(StorageKeyView(destination, targetSlot), targetValue);
  const Bytes creatorBefore = fixture.accounts.at(creator)->serialize();
  for (unsigned attempt = 0; attempt < 16; ++attempt) {
    INFO("repeated actual CREATE2 attempt " << attempt);
    Gas gas(1'000'000);
    EncodedSaltCreateMessage msg(creator, gas, uint256_t(17), initcode, salt);
    CHECK_THROWS_WITH(fixture.executor.execute(msg),
      Catch::Matchers::ContainsSubstring("creation destination collides"));
    CHECK_FALSE(fixture.accounts.contains(destination));
    CHECK(fixture.accounts.at(creator)->serialize() == creatorBefore);
    CHECK(fixture.storage.size() == 4097);
    CHECK(fixture.storage.at(StorageKeyView(destination, targetSlot)) == targetValue);
    CHECK(fixture.code.empty());
  }
}

#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
TEST_CASE("Native constructor decodes explicit fixed arrays and rejects truncation", "[integration][contract][abi-fixed-array-constructor][abi-fixed-array-type]") {
  using ABI::FixedArray;
  struct ConstructorProbe {
    using ConstructorArguments =
      std::tuple<const FixedArray<uint256_t, 2>&, const FixedArray<std::string, 2>&>;
    FixedArray<uint256_t, 2> staticValue;
    FixedArray<std::string, 2> dynamicValue;
    ConstructorProbe(const FixedArray<uint256_t, 2>& a,
                     const FixedArray<std::string, 2>& b, unsigned& constructions)
      : staticValue(a), dynamicValue(b) { ++constructions; }
  };
  const auto calldata = [](const Bytes& args) {
    Bytes input{0, 0, 0, 0}; // EVMCConv strips the four-byte create selector.
    input.insert(input.end(), args.begin(), args.end());
    return input;
  };
  const auto decode = [](const Bytes& input) {
    evmc_message message{};
    message.input_data = input.data();
    message.input_size = input.size();
    return ContractFactory::setupNewContractArgs<ConstructorProbe>(message);
  };
  const FixedArray<uint256_t, 2> expectedStatic{1, 2};
  const FixedArray<std::string, 2> expectedDynamic{"A", "BC"};
  const Bytes emitted = ABI::Encoder::encodeData(expectedStatic, expectedDynamic);
  REQUIRE(emitted.size() == 9 * 32);
  unsigned constructions = 0;
  SECTION("valid fixed arrays reach construction") {
    const auto decoded = decode(calldata(emitted));
    const auto created = std::apply(
      [&](const auto& a, const auto& b) { return ConstructorProbe(a, b, constructions); },
      decoded);
    REQUIRE(created.staticValue == expectedStatic);
    REQUIRE(created.dynamicValue == expectedDynamic);
    REQUIRE(constructions == 1);
  }
  SECTION("truncated static fixed array prevents construction") {
    Bytes malformed = emitted;
    malformed.resize(32 + 1); // The two inline words of the first fixed array are truncated.
    REQUIRE_THROWS_AS(decode(calldata(malformed)), std::length_error);
    REQUIRE(constructions == 0);
  }
  SECTION("truncated nested dynamic fixed array prevents construction") {
    Bytes malformed = emitted;
    malformed.resize(4 * 32 + 1); // Pointer head intact; the dynamic fixed-array tail is cut.
    REQUIRE_THROWS_AS(decode(calldata(malformed)), std::length_error);
    REQUIRE(constructions == 0);
  }
  SECTION("invalid fixed-array offset prevents construction") {
    Bytes malformed = emitted;
    malformed[2 * 32 + 31] = 0x41; // Unaligned pointer to the dynamic fixed-array body.
    REQUIRE_THROWS_AS(decode(calldata(malformed)), std::length_error);
    REQUIRE(constructions == 0);
  }
}
#else
TEST_CASE("Native constructor decodes explicit fixed arrays and rejects truncation", "[integration][contract][abi-fixed-array-constructor][abi-fixed-array-type]") {
  FAIL("ABI::FixedArray T[N] support is absent in this baseline");
}
#endif

#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
namespace TFixedArrayRegistered {
  using Numbers = ABI::FixedArray<uint256_t, 2>;
  using Strings = ABI::FixedArray<std::string, 2>;

  // Test-local type: no change to ContractTypes or production registration.
  class Probe : public DynamicContract {
   public:
    using ConstructorArguments = std::tuple<const Numbers&, const Strings&>;
    static inline unsigned constructions = 0;
    static inline unsigned invocations = 0;
    Numbers numbers;
    Strings strings;

    Probe(const Numbers& a, const Strings& b, const Address& address,
          const Address& creator, const uint64_t& chainId)
      : DynamicContract("FixedArrayRegisteredProbe", address, creator, chainId),
        numbers(a), strings(b) {
      registerContract();
      registerContractFunctions();
      ++constructions;
    }

    Numbers fixedRegistered(const Numbers& a, const Strings& b) {
      ++invocations;
      numbers = a;
      strings = b;
      FixedRegistered(EventParam<Numbers, true>(a), EventParam<Strings, false>(b));
      return a;
    }

    void FixedRegistered(const EventParam<Numbers, true>& a,
                         const EventParam<Strings, false>& b) {
      emitEvent("FixedRegistered", std::make_tuple(a, b));
    }

    static void registerContract() {
      ContractReflectionInterface::registerContractMethods<Probe>(
        std::vector<std::string>{"numbers", "strings"},
        std::make_tuple("fixedRegistered", &Probe::fixedRegistered,
          FunctionTypes::NonPayable, std::vector<std::string>{"numbers", "strings"}));
      ContractReflectionInterface::registerContractEvents<Probe>(
        std::make_tuple("FixedRegistered", false, &Probe::FixedRegistered,
          std::vector<std::string>{"numbers", "strings"}));
    }

   protected:
    void registerContractFunctions() override {
      registerMemberFunctions(std::make_tuple(
        "fixedRegistered", &Probe::fixedRegistered, FunctionTypes::NonPayable, this));
    }
  };

  struct TempRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
      ("bdk-fixed-array-registered-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TempRoot() { std::filesystem::create_directories(path); }
    ~TempRoot() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  };

  Bytes literalArguments() {
    // uint256[2]{1,2}, string[2]{"A","BC"}: three root head words,
    // two array-relative offsets, then two length/content pairs. No encoder.
    return Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000060"
      "0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000080"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "4100000000000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "4243000000000000000000000000000000000000000000000000000000000000");
  }

  Bytes literalEventData() {
    // Only string[2] is nonindexed: its root offset is 0x20, not 0x60.
    return Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000020"
      "0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000080"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "4100000000000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "4243000000000000000000000000000000000000000000000000000000000000");
  }

  void requireLiteralEvent(const Event& event, const Address& address) {
    REQUIRE(event.getAddress() == address);
    REQUIRE_FALSE(event.isAnonymous());
    REQUIRE(event.getData() == literalEventData());
    REQUIRE(event.getTopics().size() == 2);
    // Independent Keccak literals: signature and W(1)||W(2) indexed preimage.
    REQUIRE(event.getTopics()[0].asBytes() == Hex::toBytes(
      "09bf389689c9981f8d78770d05c1659ee866a71483dd5d0784eaf16398aef16f"));
    REQUIRE(event.getTopics()[1].asBytes() == Hex::toBytes(
      "e90b7bceb6e7df5418fb78d8ee546e97c83a08bbccc01a0644d599ccd2a7c2e0"));
  }
}
#endif

TEST_CASE("Registered native fixed arrays construct dispatch return and emit literal events",
          "[integration][contract][abi-fixed-array-type][abi-fixed-array-registered]") {
#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
  using namespace TFixedArrayRegistered;
  Probe::constructions = 0;
  Probe::invocations = 0;
  Probe::registerContract();
  const Numbers numbers{1, 2};
  const Strings strings{"A", "BC"};
  const Address owner = bytes::hex("0x000000000000000000000000000000000000fa01");
  const Address target = bytes::hex("0x000000000000000000000000000000000000fa02");
  TempRoot root;
  // Construction only; start() is never called, so this uses real Storage and
  // ContractHost without launching a chain or its companion processes.
  Blockchain chain(SDKTestSuite::getOptionsForTest(root.path.string()), "fixed-array-registered");
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  ExecutionContext context = ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(owner).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  REQUIRE(vm != nullptr);
  ContractHost host(vm.get(), chain.storage(), Hash{}, context);

  using Factory = std::function<void(const evmc_message&, const Address&,
    ExecutionContext::Contracts&, const uint64_t&, ContractHost*)>;
  boost::unordered_flat_map<Functor, Factory, SafeHash> factories;
  ContractFactory::addContractFuncs<Probe>(&ContractFactory::createNewContract<Probe>, factories);
  REQUIRE(factories.size() == 1);
  REQUIRE(ContractReflectionInterface::getConstructorArgumentTypesString<Probe>() ==
    "uint256[2],string[2]");
  const auto constructorSelector = UintConv::uint32ToBytes(factories.begin()->first.value);
  const auto create = [&](const Bytes& arguments) {
    Bytes input(constructorSelector.begin(), constructorSelector.end());
    input.insert(input.end(), arguments.begin(), arguments.end());
    evmc_message message{};
    message.sender = bytes::cast<evmc_address>(owner);
    message.input_data = input.data();
    message.input_size = input.size();
    factories.begin()->second(message, target, contracts, uint64_t(1), &host);
  };
  const auto publishedEvents = [&] {
    return chain.storage().events().getEvents(EventsDB::Filters{.address = target}, 3);
  };

  SECTION("registered factory encoded and packed calls return and emit literal words") {
    create(literalArguments());
    REQUIRE(Probe::constructions == 1);
    REQUIRE(contracts.contains(target));
    REQUIRE(context.getAccount(target).getContractType() == ContractType::CPP);
    auto& probe = dynamic_cast<Probe&>(context.getContract(target));
    REQUIRE(probe.numbers == numbers);
    REQUIRE(probe.strings == strings);
    REQUIRE(Probe::invocations == 0);

    // Keccak("fixedRegistered(uint256[2],string[2])") begins bccc2a0a.
    Bytes input = Hex::toBytes("bccc2a0a");
    const Bytes arguments = literalArguments();
    input.insert(input.end(), arguments.begin(), arguments.end());
    const Bytes expectedReturn = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002");
    Gas encodedGas(1'000'000);
    EncodedCallMessage encoded(owner, target, encodedGas, uint256_t(0), input);
    const auto encodedReturn = host.stage(encoded);
    const auto encodedStagedEvents = context.getEvents();
    host.finalize(ContractHost::Outcome::Success);
    REQUIRE(encodedReturn == expectedReturn);
    REQUIRE(Probe::invocations == 1);
    REQUIRE(probe.numbers == numbers);
    REQUIRE(probe.strings == strings);
    REQUIRE(encodedStagedEvents.size() == 1);
    requireLiteralEvent(encodedStagedEvents[0], target);
    REQUIRE(context.getEvents().empty());
    const auto encodedEvents = publishedEvents();
    REQUIRE(encodedEvents.size() == 1);
    requireLiteralEvent(encodedEvents[0], target);

    BaseContract caller("FixedArrayTestCaller", owner, owner, uint64_t(1));
    Gas packedGas(1'000'000);
    PackedCallMessage<decltype(&Probe::fixedRegistered), const Numbers&, const Strings&> packed(
      owner, target, packedGas, uint256_t(0), caller, &Probe::fixedRegistered, numbers, strings);
    REQUIRE(messageInputEncoded(packed) == input);
    const auto packedReturn = host.stage(packed);
    const auto packedStagedEvents = context.getEvents();
    host.finalize(ContractHost::Outcome::Success);
    REQUIRE(packedReturn == numbers);
    REQUIRE(Probe::invocations == 2);
    REQUIRE(packedStagedEvents.size() == 1);
    requireLiteralEvent(packedStagedEvents[0], target);
    REQUIRE(context.getEvents().empty());
    const auto packedEvents = publishedEvents();
    REQUIRE(packedEvents.size() == 2);
    requireLiteralEvent(packedEvents[0], target);
    requireLiteralEvent(packedEvents[1], target);
  }

  SECTION("truncated fixed constructor rejects before construction or publication") {
    Bytes malformed = literalArguments();
    malformed.resize(33);
    REQUIRE_THROWS_AS(create(malformed), std::length_error);
    REQUIRE(Probe::constructions == 0);
    REQUIRE_FALSE(contracts.contains(target));
    REQUIRE_FALSE(context.accountExists(target));
    REQUIRE(context.getEvents().empty());
  }

  SECTION("unaligned fixed constructor rejects before construction or publication") {
    Bytes malformed = literalArguments();
    malformed[2 * 32 + 31] = 0x61;
    REQUIRE_THROWS_AS(create(malformed), std::length_error);
    REQUIRE(Probe::constructions == 0);
    REQUIRE_FALSE(contracts.contains(target));
    REQUIRE_FALSE(context.accountExists(target));
    REQUIRE(context.getEvents().empty());
  }

  SECTION("truncated registered method rejects before invocation or event") {
    create(literalArguments());
    REQUIRE(Probe::constructions == 1);
    REQUIRE(contracts.contains(target));
    Bytes input = Hex::toBytes("bccc2a0a");
    const Bytes arguments = literalArguments();
    input.insert(input.end(), arguments.begin(), arguments.begin() + 33);
    Gas gas(1'000'000);
    EncodedCallMessage message(owner, target, gas, uint256_t(0), input);
    REQUIRE_THROWS(host.execute(message));
    REQUIRE(Probe::invocations == 0);
    REQUIRE_FALSE(contracts.contains(target));
    REQUIRE_FALSE(context.accountExists(target));
    REQUIRE(context.getEvents().empty());
    REQUIRE(publishedEvents().empty());
  }

  SECTION("unaligned registered method rejects before invocation or event") {
    create(literalArguments());
    REQUIRE(Probe::constructions == 1);
    REQUIRE(contracts.contains(target));
    Bytes input = Hex::toBytes("bccc2a0a");
    Bytes arguments = literalArguments();
    arguments[2 * 32 + 31] = 0x61;
    input.insert(input.end(), arguments.begin(), arguments.end());
    Gas gas(1'000'000);
    EncodedCallMessage message(owner, target, gas, uint256_t(0), input);
    REQUIRE_THROWS(host.execute(message));
    REQUIRE(Probe::invocations == 0);
    REQUIRE_FALSE(contracts.contains(target));
    REQUIRE_FALSE(context.accountExists(target));
    REQUIRE(context.getEvents().empty());
    REQUIRE(publishedEvents().empty());
  }
#else
  FAIL("Registered native fixed-array fixture requires the additive ABI::FixedArray capability");
#endif
}

namespace TNativeCreationNonce {
using namespace TCreateExactStorageControls;

// Two ordinary EVM CALLs to the native manager. Both consume the identical
// calldata selector; a failed child explicitly reverts the outer EVM frame.
Bytes twice(const Address& manager) {
  Bytes code{0x36, 0x60, 0x00, 0x60, 0x00, 0x37}; // copy calldata to memory
  std::vector<size_t> failureOffsets;
  for (unsigned i = 0; i < 2; ++i) {
    const Bytes args{0x60,0x00,0x60,0x00,0x36,0x60,0x00,0x60,0x00,0x73};
    code.insert(code.end(), args.begin(), args.end());
    code.insert(code.end(), manager.begin(), manager.end());
    code.insert(code.end(), {0x5a,0xf1,0x15,0x60}); // GAS CALL ISZERO PUSH1
    failureOffsets.push_back(code.size());
    code.insert(code.end(), {0x00,0x57}); // patched label, JUMPI
  }
  code.push_back(0x00); // STOP
  const auto failure = static_cast<uint8_t>(code.size());
  code.insert(code.end(), {0x5b,0x60,0x00,0x60,0x00,0xfd});
  for (const auto offset : failureOffsets) code[offset] = failure;
  return code;
}

Address packed(ManagerPretransferFrame& frame, Gas& gas) {
  BaseContract caller("NonceCaller", frame.creator, frame.creator, uint64_t(1));
  PackedCreateMessage<StorageSeedProbe> msg(frame.creator, gas, uint256_t(0), caller);
  return frame.host->execute(msg);
}

void encoded(ManagerPretransferFrame& frame, Gas& gas) {
  const Bytes input = frame.creationInput();
  EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(0), input);
  frame.host->execute(msg);
}

class ThrowingProbe final : public BaseContract {
public:
  using ConstructorArguments = std::tuple<>;
  inline static unsigned attempts = 0;
  inline static bool nonstandard = false;
  ThrowingProbe(const Address& self, const Address& creator, const uint64_t& chainId)
    : BaseContract("NativeNonceThrowingProbe", self, creator, chainId) {
    ++attempts;
    if (nonstandard) throw uint32_t(7);
    throw DynamicException("nonce constructor failure");
  }
  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<ThrowingProbe>({});
  }
};
}

TEST_CASE("Internal native creation advances one nonce across encoded and packed routes",
          "[unit][contract][native-creation-mirror-guard]") {
  using namespace TNativeCreationNonce;
  for (const auto type : {ContractType::CPP, ContractType::EVM}) {
    for (const bool packedFirst : {false, true}) {
      DYNAMIC_SECTION("creator type " << int(type) << " packed first " << packedFirst) {
        ManagerPretransferFrame frame(SDKTestSuite::createTestDumpPath("nativeNonceRoutes"), false);
        frame.fixture.accounts.at(frame.creator)->contractType = type;
        frame.fixture.accounts.at(frame.creator)->nonce = 7;
        const auto first = generateContractAddress(uint64_t(7), frame.creator);
        const auto second = generateContractAddress(uint64_t(8), frame.creator);
        Gas gas(3'000'000);
        const unsigned before = StorageSeedProbe::constructionCount;
        if (packedFirst) CHECK(packed(frame, gas) == first);
        else REQUIRE_NOTHROW(encoded(frame, gas));
        CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == 8);
        REQUIRE(frame.fixture.contracts.contains(first));
        const auto* identity = frame.fixture.contracts.at(first).get();
        if (packedFirst) REQUIRE_NOTHROW(encoded(frame, gas));
        else CHECK(packed(frame, gas) == second);
        CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == 9);
        CHECK(frame.fixture.contracts.contains(second));
        CHECK(frame.fixture.contracts.at(first).get() == identity);
        CHECK(StorageSeedProbe::constructionCount == before + 2);
        frame.host.reset(); // successful root commits both creations
        CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == 9);
        CHECK(frame.fixture.contracts.contains(first));
        CHECK(frame.fixture.contracts.contains(second));
      }
    }
  }
}

TEST_CASE("Native internal creator overflow rejects before construction and never wraps",
          "[unit][contract][native-creation-mirror-guard]") {
  using namespace TNativeCreationNonce;
  const uint64_t maximum = std::numeric_limits<uint64_t>::max();
  for (const auto type : {ContractType::CPP, ContractType::EVM}) {
    for (const bool usePacked : {false, true}) {
      DYNAMIC_SECTION("creator type " << int(type) << " packed " << usePacked) {
        ManagerPretransferFrame frame(SDKTestSuite::createTestDumpPath("nativeNonceOverflow"), false);
        frame.fixture.accounts.at(frame.creator)->contractType = type;
        frame.fixture.accounts.at(frame.creator)->nonce = maximum;
        const unsigned before = StorageSeedProbe::constructionCount;
        const Bytes accountBefore = frame.fixture.accounts.at(frame.creator)->serialize();
        Gas gas(3'000'000);
        if (usePacked) CHECK_THROWS(packed(frame, gas));
        else CHECK_THROWS(encoded(frame, gas));
        CHECK(StorageSeedProbe::constructionCount == before);
        CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == accountBefore);
        CHECK(frame.fixture.contracts.size() == 1);
        CHECK_FALSE(frame.fixture.accounts.contains(generateContractAddress(maximum, frame.creator)));
        CHECK_FALSE(frame.fixture.accounts.contains(generateContractAddress(uint64_t(0), frame.creator)));
        frame.host.reset();
        CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == accountBefore);
      }
    }
  }
  SECTION("A later root preserves the committed MAX-1 creation") {
    ManagerPretransferFrame frame(SDKTestSuite::createTestDumpPath("nativeNonceCommitted"), false);
    frame.fixture.accounts.at(frame.creator)->contractType = ContractType::CPP;
    frame.fixture.accounts.at(frame.creator)->nonce = maximum - 1;
    const auto destination = generateContractAddress(maximum - 1, frame.creator);
    const unsigned before = StorageSeedProbe::constructionCount;
    Gas createGas(3'000'000);
    REQUIRE_NOTHROW(encoded(frame, createGas));
    CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == maximum);
    REQUIRE(frame.fixture.contracts.contains(destination));
    REQUIRE(frame.fixture.accounts.contains(destination));
    const auto* identity = frame.fixture.contracts.at(destination).get();
    const Bytes committedCreator = frame.fixture.accounts.at(frame.creator)->serialize();
    const Bytes committedDestination = frame.fixture.accounts.at(destination)->serialize();

    frame.host.reset();
    frame.host = std::make_unique<ContractHost>(
      frame.fixture.vm.get(), frame.chain.storage(), Hash{}, frame.fixture.context);
    Gas failureGas(3'000'000);
    REQUIRE_THROWS_WITH(packed(frame, failureGas),
      Catch::Matchers::ContainsSubstring("creator nonce exhausted"));
    frame.host.reset();

    CHECK(StorageSeedProbe::constructionCount == before + 1);
    CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == committedCreator);
    REQUIRE(frame.fixture.contracts.contains(destination));
    REQUIRE(frame.fixture.accounts.contains(destination));
    CHECK(frame.fixture.contracts.at(destination).get() == identity);
    CHECK(frame.fixture.accounts.at(destination)->serialize() == committedDestination);
    CHECK(frame.fixture.contracts.size() == 2); // manager and committed child
    CHECK_FALSE(frame.fixture.accounts.contains(generateContractAddress(maximum, frame.creator)));
    CHECK_FALSE(frame.fixture.accounts.contains(frame.destination));
    CHECK(frame.fixture.context.getEvents().empty());
  }
  SECTION("A failure in the same root rolls back the staged MAX-1 creation") {
    ManagerPretransferFrame frame(SDKTestSuite::createTestDumpPath("nativeNonceStaged"), false);
    frame.fixture.accounts.at(frame.creator)->contractType = ContractType::CPP;
    frame.fixture.accounts.at(frame.creator)->nonce = maximum - 1;
    const auto destination = generateContractAddress(maximum - 1, frame.creator);
    const Bytes originalCreator = frame.fixture.accounts.at(frame.creator)->serialize();
    const unsigned before = StorageSeedProbe::constructionCount;
    const Bytes input = frame.creationInput();
    Gas createGas(3'000'000);
    EncodedCallMessage create(frame.creator, frame.manager, createGas, uint256_t(0), input);
    REQUIRE_NOTHROW(frame.host->stage(create));
    CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == maximum);
    REQUIRE(frame.fixture.contracts.contains(destination));
    REQUIRE(frame.fixture.accounts.contains(destination));

    Gas failureGas(3'000'000);
    BaseContract caller("NonceCaller", frame.creator, frame.creator, uint64_t(1));
    PackedCreateMessage<StorageSeedProbe> fail(frame.creator, failureGas, uint256_t(0), caller);
    REQUIRE_THROWS_WITH(frame.host->stage(fail),
      Catch::Matchers::ContainsSubstring("creator nonce exhausted"));
    REQUIRE_NOTHROW(frame.host->finalize(ContractHost::Outcome::Failure));
    frame.host.reset();

    CHECK(StorageSeedProbe::constructionCount == before + 1);
    CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == originalCreator);
    CHECK(frame.fixture.contracts.size() == 1); // manager only
    CHECK_FALSE(frame.fixture.contracts.contains(destination));
    CHECK_FALSE(frame.fixture.accounts.contains(destination));
    CHECK_FALSE(frame.fixture.accounts.contains(generateContractAddress(maximum, frame.creator)));
    CHECK_FALSE(frame.fixture.accounts.contains(frame.destination));
    CHECK(frame.fixture.context.getEvents().empty());
  }
}

TEST_CASE("Native creator nonce and publication roll back on failure and simulation",
          "[unit][contract][native-creation-mirror-guard]") {
  using namespace TNativeCreationNonce;
  ManagerPretransferFrame frame(SDKTestSuite::createTestDumpPath("nativeNonceRollback"), false);
  frame.fixture.accounts.at(frame.creator)->contractType = ContractType::EVM;
  const unsigned before = StorageSeedProbe::constructionCount;
  Gas gas(3'000'000);
  SECTION("ordinary nonstatic simulation discards a successful native creation") {
    const Bytes input = frame.creationInput();
    EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(0), input);
    REQUIRE_NOTHROW(frame.host->simulate(msg));
    CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == 1);
    REQUIRE(frame.fixture.contracts.contains(frame.destination));
    CHECK(StorageSeedProbe::constructionCount == before + 1);
  }
  SECTION("later failure discards prior successful child and rejects further publication") {
    const Bytes valid = frame.creationInput();
    EncodedCallMessage setup(frame.creator, frame.manager, gas, uint256_t(0), valid);
    REQUIRE_NOTHROW(frame.host->stage(setup));
    CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == 1);
    const Bytes invalid{0xde,0xad,0xbe,0xef};
    EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(0), invalid);
    CHECK_THROWS(frame.host->stage(msg));
    const auto* firstIdentity = frame.fixture.contracts.at(frame.destination).get();
    EncodedCallMessage nextCall(frame.creator, frame.manager, gas, uint256_t(0), valid);
    CHECK_THROWS(frame.host->stage(nextCall));
    // A native failure requires failed continuation and exact rollback. It does not promise
    // that an attempted constructor was never entered before failure surfaced.
    CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == 1);
    CHECK(frame.fixture.contracts.at(frame.destination).get() == firstIdentity);
    CHECK(frame.fixture.contracts.size() == 2); // manager plus original child
    const auto next = generateContractAddress(uint64_t(1), frame.creator);
    CHECK_FALSE(frame.fixture.contracts.contains(next));
    CHECK_FALSE(frame.fixture.accounts.contains(next));
  }
  SECTION("constructor throw restores the creator and destination") {
    ThrowingProbe::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<ThrowingProbe>>(frame.createFuncs);
    const std::string signature = "createNew" + Utils::getRealTypeName<ThrowingProbe>() + "Contract()";
    const auto hash = Utils::sha3(Utils::create_view_span(signature));
    const Bytes input(hash.begin(), hash.begin() + 4);
    EncodedCallMessage msg(frame.creator, frame.manager, gas, uint256_t(0), input);
    const unsigned attempts = ThrowingProbe::attempts;
    CHECK_THROWS(frame.host->execute(msg));
    CHECK(ThrowingProbe::attempts == attempts + 1);
  }
  SECTION("gas exhaustion cannot run a constructor") {
    Gas tiny(1);
    CHECK_THROWS(encoded(frame, tiny));
    CHECK(StorageSeedProbe::constructionCount == before);
  }
  SECTION("nonzero storage collision cannot run a constructor") {
    frame.fixture.storage.emplace(StorageKeyView(frame.destination, frame.slot), frame.word);
    CHECK_THROWS(encoded(frame, gas));
    CHECK(StorageSeedProbe::constructionCount == before);
    CHECK(frame.fixture.storage.at(StorageKeyView(frame.destination, frame.slot)) == frame.word);
  }
  frame.host.reset();
  CHECK(frame.fixture.context.getAccount(frame.creator).getNonce() == 0);
  CHECK_FALSE(frame.fixture.contracts.contains(frame.destination));
  CHECK_FALSE(frame.fixture.accounts.contains(frame.destination));
  CHECK(frame.fixture.context.getEvents().empty());
}

TEST_CASE("Real EVM native creation preserves next addresses across snapshot restart",
          "[integration][contract][native-creation-mirror-guard]") {
  using namespace TNativeCreationNonce;
  installStorageSeedProbe();
  const auto root = SDKTestSuite::createTestDumpPath("nativeNonceReplay");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const PrivKey key = Hash(bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  const Address manager = ProtocolContractAddresses.at("ContractManager");
  const std::string signature = "createNew" + Utils::getRealTypeName<StorageSeedProbe>() + "Contract()";
  const auto hash = Utils::sha3(Utils::create_view_span(signature));
  const Bytes input(hash.begin(), hash.begin() + 4);
  const auto apply = [&](State& state, std::optional<Address> to, const Bytes& data,
                         uint64_t nonce, uint64_t height) {
    TxBlock tx(to, sender, data, options.getChainID(), uint256_t(nonce), uint256_t(0),
      uint256_t(0), uint256_t(2'500'000'000), uint256_t(3'000'000), key, {});
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)), Hash{}, Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash{}, Hash{});
    std::vector<bool> success; std::vector<uint64_t> used;
    std::vector<CometValidatorUpdate> updates;
    state.processBlock(block, success, used, updates);
    REQUIRE(success.size() == 1);
    REQUIRE(used.size() == 1);
    CHECK(used.front() > 0);
    return bool(success.front());
  };
  Blockchain chain(options, root);
  chain.state().initChain(9, 1'700'000'000ULL, {{validator, 10}});
  chain.state().setBalance(sender, uint256_t(1'000'000'000'000'000'000ULL));
  REQUIRE(apply(chain.state(), manager, input, 0, 10)); // State owns EOA increment
  CHECK(chain.state().getNativeNonce(sender) == 1);
  const Address native = generateContractAddress(uint64_t(0), sender);
  const auto deployedNative = chain.state().getCppContracts();
  CHECK(std::any_of(deployedNative.begin(), deployedNative.end(), [&](const auto& c) { return c.second == native; }));
  const Bytes runtime = twice(manager);
  REQUIRE(runtime.size() < 256);
  Bytes init{0x60,static_cast<uint8_t>(runtime.size()),0x60,0x0c,0x60,0x00,0x39,
             0x60,static_cast<uint8_t>(runtime.size()),0x60,0x00,0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  REQUIRE(apply(chain.state(), std::nullopt, init, 1, 11));
  const Address evm = generateContractAddress(uint64_t(1), sender);
  CHECK(chain.state().getNativeNonce(evm) == 1);
  REQUIRE(apply(chain.state(), evm, input, 2, 12));
  CHECK(chain.state().getNativeNonce(sender) == 3);
  CHECK(chain.state().getNativeNonce(evm) == 3);
  const std::string snapshot = root + "/snapshot";
  chain.state().saveSnapshot(snapshot);
  REQUIRE(apply(chain.state(), evm, input, 3, 13));
  const auto uninterrupted = chain.state().getCppContracts();
  for (uint64_t nonce = 1; nonce <= 4; ++nonce) {
    const Address expected = generateContractAddress(nonce, evm);
    CHECK(std::any_of(uninterrupted.begin(), uninterrupted.end(), [&](const auto& c) { return c.second == expected; }));
  }
  const auto replayRoot = SDKTestSuite::createTestDumpPath("nativeNonceReplayRestored");
  Blockchain restored(SDKTestSuite::getOptionsForTest(replayRoot), replayRoot);
  restored.state().loadSnapshot(snapshot, false);
  CHECK(restored.state().getNativeNonce(evm) == 3);
  REQUIRE(apply(restored.state(), evm, input, 3, 13));
  CHECK(restored.state().getNativeNonce(sender) == 4);
  CHECK(restored.state().getNativeNonce(evm) == 5);
  CHECK(chain.state().getNativeNonce(evm) == 5);
  CHECK(restored.state().getCppContracts() == uninterrupted);
  CHECK(restored.state().getEvmContracts() == chain.state().getEvmContracts());
}

namespace TNativeCreationNonce {
class CatchingCreator final : public DynamicContract {
public:
  CatchingCreator(const Address& self, const Address& creator, const uint64_t& chainId)
    : DynamicContract("NativeNonceCatchingCreator", self, creator, chainId) {
    registerContractFunctions();
  }
  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<CatchingCreator>(
      std::vector<std::string>{},
      std::make_tuple("createThenCatch", &CatchingCreator::createThenCatch,
        FunctionTypes::NonPayable, std::vector<std::string>{}));
  }
  void createThenCatch() {
    getHost()->callCreateContract<StorageSeedProbe>(*this);
    try { getHost()->callCreateContract<ThrowingProbe>(*this); }
    catch (...) { /* The runtime must still reject the entire native transaction. */ }
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("createThenCatch",
      &CatchingCreator::createThenCatch, FunctionTypes::NonPayable, this));
  }
};
}

TEST_CASE("Caught packed constructor failure poisons the native root and earlier creation",
          "[unit][contract][native-creation-mirror-guard][native-creation-caught-failure]") {
  using namespace TNativeCreationNonce;
  for (const bool nonstandard : {false, true}) {
    for (const bool viaEvm : {false, true}) {
    DYNAMIC_SECTION("nonstandard constructor exception " << nonstandard << " via EVM " << viaEvm) {
      struct ResetExceptionMode { ~ResetExceptionMode() { ThrowingProbe::nonstandard = false; } } reset;
      ThrowingProbe::nonstandard = nonstandard;
        ManagerPretransferFrame frame(SDKTestSuite::createTestDumpPath("nativeNonceCaughtConstructor"), false);
        CatchingCreator::registerContract();
        ThrowingProbe::registerContract();
        ContractFactory::addAllContractFuncs<std::tuple<ThrowingProbe>>(frame.createFuncs);
        frame.fixture.accounts.at(frame.creator)->contractType = ContractType::CPP;
        frame.fixture.accounts.at(frame.creator)->nonce = 3;
        frame.fixture.contracts.emplace(frame.creator,
          std::make_unique<CatchingCreator>(frame.creator, frame.creator, uint64_t(1)));
        const auto* creatorIdentity = frame.fixture.contracts.at(frame.creator).get();
        const Bytes creatorBefore = frame.fixture.accounts.at(frame.creator)->serialize();
        const auto first = generateContractAddress(uint64_t(3), frame.creator);
        const auto second = generateContractAddress(uint64_t(4), frame.creator);
        const unsigned attempts = ThrowingProbe::attempts;
        const auto input = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<>("createThenCatch").value);
        const Address external = bytes::hex("0x5900000000000000000000000000000000000002");
        Gas gas(3'000'000);
        const Address forwarder = bytes::hex("0x5900000000000000000000000000000000000003");
        Address recipient = frame.creator;
        if (viaEvm) {
          // Forward calldata to the native creator, discard CALL's success bit and
          // STOP successfully even when native execution failed. The runtime still aborts
          // the whole root; an EVM catch cannot publish the earlier native child.
          Bytes runtime{0x36,0x60,0x00,0x60,0x00,0x37,
            0x60,0x00,0x60,0x00,0x36,0x60,0x00,0x60,0x00,0x73};
          runtime.insert(runtime.end(), frame.creator.begin(), frame.creator.end());
          runtime.insert(runtime.end(), {0x5a,0xf1,0x50,0x00}); // GAS CALL POP STOP
          auto code = std::make_shared<Bytes>(std::move(runtime));
          const auto hash = Utils::sha3(*code);
          frame.fixture.accounts.emplace(forwarder, Account(0, 1));
          auto& account = *frame.fixture.accounts.at(forwarder);
          account.contractType = ContractType::EVM;
          account.code = code;
          account.codeHash = hash;
          frame.fixture.code.emplace(hash, code);
          recipient = forwarder;
        }
        const auto evmCodeCount = frame.fixture.code.size();
        const auto* forwarderIdentity = viaEvm ? frame.fixture.accounts.at(forwarder).get() : nullptr;
        EncodedCallMessage msg(external, recipient, gas, uint256_t(0), input);
        CHECK_THROWS(frame.host->execute(msg));
        CHECK(ThrowingProbe::attempts == attempts + 1);
        frame.host.reset();
        CHECK(frame.fixture.accounts.at(frame.creator)->serialize() == creatorBefore);
        CHECK(frame.fixture.contracts.at(frame.creator).get() == creatorIdentity);
        CHECK(frame.fixture.contracts.size() == 2); // manager and original creator
        CHECK_FALSE(frame.fixture.contracts.contains(first));
        CHECK_FALSE(frame.fixture.accounts.contains(first));
        CHECK_FALSE(frame.fixture.contracts.contains(second));
        CHECK_FALSE(frame.fixture.accounts.contains(second));
        CHECK(frame.fixture.context.getEvents().empty());
        CHECK(frame.fixture.code.size() == evmCodeCount);
        if (viaEvm) CHECK(frame.fixture.accounts.at(forwarder).get() == forwarderIdentity);
    }
    }
  }
}
