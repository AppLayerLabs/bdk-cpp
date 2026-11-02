/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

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
      REQUIRE(sdk.getNativeNonce(createContractAddress) == 2); // 1 when contract was created + 1 when contract called CREATE, CREATE2 does **NOT** increment nonce
      REQUIRE(newContractAddress == generateContractAddress(1, createContractAddress));
      Bytes init_code = Hex::toBytes("6080604052348015600e575f80fd5b506040516101493803806101498339818101604052810190602e9190606b565b805f81905550506091565b5f80fd5b5f819050919050565b604d81603d565b81146056575f80fd5b50565b5f815190506065816046565b92915050565b5f60208284031215607d57607c6039565b5b5f6088848285016059565b91505092915050565b60ac8061009d5f395ff3fe6080604052348015600e575f80fd5b50600436106026575f3560e01c80633fa4f24514602a575b5f80fd5b60306044565b604051603b9190605f565b60405180910390f35b5f5481565b5f819050919050565b6059816049565b82525050565b5f60208201905060705f8301846052565b9291505056fea2646970667358221220800668e87144b8625a7e59ac82528e013d51d6ed08562ba8b641f0a2e66c0f3764736f6c634300081a00330000000000000000000000000000000000000000000000000000000000000064");
      REQUIRE(newContractAddressCreate2 == generateContractAddress(createContractAddress, salt, init_code));

      // For coverage
      std::string contractCode = "6080604052348015600e575f80fd5b50600436106026575f3560e01c80633fa4f24514602a575b5f80fd5b60306044565b604051603b9190605f565b60405180910390f35b5f5481565b5f819050919050565b6059816049565b82525050565b5f60208201905060705f8301846052565b9291505056fea2646970667358221220800668e87144b8625a7e59ac82528e013d51d6ed08562ba8b641f0a2e66c0f3764736f6c634300081a0033";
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

