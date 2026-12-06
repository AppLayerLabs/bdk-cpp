#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "utils/hex.h"
#include "../sdktestsuite.hpp"

#include <initializer_list>
#include <iostream>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

// This file checks: "Compare valid and invalid bool/address/bytesN
// words with a Solidity reference decoder; require deterministic rejection
// before method invocation."
//
// The reference decoder is real compiled Solidity: the OpenZeppelin v5
// ERC721 "RareNFT" creation code already checked in as the EVM benchmark
// fixture (tests/benchmark/erc721.cpp, copied byte for byte below). Its CBOR
// metadata ends in 0x64736f6c6343 0x00081a ("solc" 0.8.26), so every external
// function decodes its calldata with ABI coder v2, which validates each
// static argument word and reverts with empty return data when a bool is not
// 0/1, an address has a nonzero upper 12 bytes, or a bytesN has nonzero
// padding. Its external functions provide the three scalar kinds:
//   supportsInterface(bytes4)              0x01ffc9a7  view
//   isApprovedForAll(address,address)      0xe985e9c5  view
//   setApprovalForAll(address,bool)        0xa22cb465  state-changing
//
// Every word of the validity table (abi-scalar-canonical.cpp) is
// sent through the EVM to that decoder and to BDK's native decoder at
// heights 10 and 11 and the default decoder. Solidity rejection (an EVM
// revert with empty data) must coincide with BDK rejection, and for accepted
// words the value Solidity acted on must equal the value BDK decoded. The
// EVM side runs at a chain height at or below 10 and again above 10.
// bytes1, bytes32 and uintN have no function in this fixture; they are
// compared against the clean-room reference codec corpus in the
// ABI property test instead.

namespace {

const Bytes rareNftCreationCode = Hex::toBytes(
  "608060405234801561000f575f80fd5b50336040518060400160405280600781526020016614985c9953919560ca1b81525060405180604001604052"
  "8060048152602001631493919560e21b815250815f908161005c9190610191565b5060016100698282610191565b5050506001600160a01b03811661"
  "009957604051631e4fbdf760e01b81525f600482015260240160405180910390fd5b6100a2816100a8565b5061024b565b600680546001600160a01b"
  "038381166001600160a01b0319831681179093556040519116919082907f8be0079c531659141344cd1fd0a4f28419497f9722a3daafe3b4186f6b64"
  "57e0905f90a35050565b634e487b7160e01b5f52604160045260245ffd5b600181811c9082168061012157607f821691505b60208210810361013f57"
  "634e487b7160e01b5f52602260045260245ffd5b50919050565b601f82111561018c57805f5260205f20601f840160051c8101602085101561016a57"
  "50805b601f840160051c820191505b81811015610189575f8155600101610176565b50505b505050565b81516001600160401b038111156101aa5761"
  "01aa6100f9565b6101be816101b8845461010d565b84610145565b6020601f8211600181146101f0575f83156101d95750848201515b5f1960038590"
  "1b1c1916600184901b178455610189565b5f84815260208120601f198516915b8281101561021f578785015182556020948501946001909201910161"
  "01ff565b508482101561023c57868401515f19600387901b60f8161c191681555b50505050600190811b01905550565b6110b1806102585f395ff3fe"
  "608060405234801561000f575f80fd5b5060043610610111575f3560e01c806370a082311161009e578063a22cb4651161006e578063a22cb4651461"
  "0228578063b88d4fde1461023b578063c87b56dd1461024e578063e985e9c514610261578063f2fde38b14610274575f80fd5b806370a08231146101"
  "f4578063715018a6146102075780638da5cb5b1461020f57806395d89b4114610220575f80fd5b806318160ddd116100e457806318160ddd14610192"
  "57806323b872dd146101a857806342842e0e146101bb5780636352211e146101ce5780636a627842146101e1575f80fd5b806301ffc9a71461011557"
  "806306fdde031461013d578063081812fc14610152578063095ea7b31461017d575b5f80fd5b610128610123366004610d3c565b610287565b604051"
  "90151581526020015b60405180910390f35b6101456102d8565b6040516101349190610da4565b610165610160366004610db6565b610367565b6040"
  "516001600160a01b039091168152602001610134565b61019061018b366004610de8565b61038e565b005b61019a61039d565b604051908152602001"
  "610134565b6101906101b6366004610e10565b6103ac565b6101906101c9366004610e10565b61043a565b6101656101dc366004610db6565b610459"
  "565b6101906101ef366004610e4a565b610463565b61019a610202366004610e4a565b610487565b6101906104cc565b6006546001600160a01b0316"
  "610165565b6101456104df565b610190610236366004610e63565b6104ee565b610190610249366004610eb0565b6104f9565b61014561025c366004"
  "610db6565b610510565b61012861026f366004610f8d565b610581565b610190610282366004610e4a565b6105ae565b5f6001600160e01b03198216"
  "6380ac58cd60e01b14806102b757506001600160e01b03198216635b5e139f60e01b145b806102d257506301ffc9a760e01b6001600160e01b031983"
  "16145b92915050565b60605f80546102e690610fbe565b80601f01602080910402602001604051908101604052809291908181526020018280546103"
  "1290610fbe565b801561035d5780601f106103345761010080835404028352916020019161035d565b820191905f5260205f20905b81548152906001"
  "019060200180831161034057829003601f168201915b5050505050905090565b5f610371826105eb565b505f82815260046020526040902054600160"
  "0160a01b03166102d2565b610399828233610623565b5050565b5f6103a760075490565b905090565b6001600160a01b0382166103da576040516332"
  "50574960e11b81525f60048201526024015b60405180910390fd5b5f6103e6838333610630565b9050836001600160a01b0316816001600160a01b03"
  "1614610434576040516364283d7b60e01b81526001600160a01b03808616600483015260248201849052821660448201526064016103d1565b505050"
  "50565b61045483838360405180602001604052805f8152506104f9565b505050565b5f6102d2826105eb565b5f61046d60075490565b905061047982"
  "82610722565b610399600780546001019055565b5f6001600160a01b0382166104b1576040516322718ad960e21b81525f60048201526024016103d1"
  "565b506001600160a01b03165f9081526003602052604090205490565b6104d461073b565b6104dd5f610768565b565b6060600180546102e690610f"
  "be565b6103993383836107b9565b6105048484846103ac565b61043484848484610857565b606061051b826105eb565b505f61053160408051602081"
  "019091525f815290565b90505f81511161054f5760405180602001604052805f81525061057a565b806105598461097d565b60405160200161056a92"
  "9190610ff6565b6040516020818303038152906040525b9392505050565b6001600160a01b039182165f908152600560209081526040808320939094"
  "16825291909152205460ff1690565b6105b661073b565b6001600160a01b0381166105df57604051631e4fbdf760e01b81525f600482015260240161"
  "03d1565b6105e881610768565b50565b5f818152600260205260408120546001600160a01b0316806102d257604051637e27328960e01b8152600481"
  "018490526024016103d1565b6104548383836001610a0d565b5f828152600260205260408120546001600160a01b039081169083161561065c576106"
  "5c818486610b11565b6001600160a01b03811615610696576106775f855f80610a0d565b6001600160a01b0381165f90815260036020526040902080"
  "545f190190555b6001600160a01b038516156106c4576001600160a01b0385165f908152600360205260409020805460010190555b5f848152600260"
  "2052604080822080546001600160a01b0319166001600160a01b0389811691821790925591518793918516917fddf252ad1be2c89b69c2b068fc378d"
  "aa952ba7f163c4a11628f55a4df523b3ef91a4949350505050565b610399828260405180602001604052805f815250610b75565b6006546001600160"
  "a01b031633146104dd5760405163118cdaa760e01b81523360048201526024016103d1565b600680546001600160a01b038381166001600160a01b03"
  "19831681179093556040519116919082907f8be0079c531659141344cd1fd0a4f28419497f9722a3daafe3b4186f6b6457e0905f90a35050565b6001"
  "600160a01b0382166107eb57604051630b61174360e31b81526001600160a01b03831660048201526024016103d1565b6001600160a01b038381165f"
  "81815260056020908152604080832094871680845294825291829020805460ff191686151590811790915591519182527f17307eab39ab6107e88998"
  "45ad3d59bd9653f200f220920489ca2b5937696c31910160405180910390a3505050565b6001600160a01b0383163b1561043457604051630a85bd01"
  "60e11b81526001600160a01b0384169063150b7a0290610899903390889087908790600401611024565b6020604051808303815f875af19250505080"
  "156108d3575060408051601f3d908101601f191682019092526108d091810190611060565b60015b61093a573d808015610900576040519150601f19"
  "603f3d011682016040523d82523d5f602084013e610905565b606091505b5080515f0361093257604051633250574960e11b81526001600160a01b03"
  "851660048201526024016103d1565b805181602001fd5b6001600160e01b03198116630a85bd0160e11b1461097657604051633250574960e11b8152"
  "6001600160a01b03851660048201526024016103d1565b5050505050565b60605f61098983610b8b565b60010190505f8167ffffffffffffffff8111"
  "156109a8576109a8610e9c565b6040519080825280601f01601f1916602001820160405280156109d2576020820181803683370190505b5090508181"
  "016020015b5f19016f181899199a1a9b1b9c1cb0b131b232b360811b600a86061a8153600a85049450846109dc57509392505050565b8080610a2157"
  "506001600160a01b03821615155b15610ae2575f610a30846105eb565b90506001600160a01b03831615801590610a5c5750826001600160a01b0316"
  "816001600160a01b031614155b8015610a6f5750610a6d8184610581565b155b15610a985760405163a9fbf51f60e01b81526001600160a01b038416"
  "60048201526024016103d1565b8115610ae05783856001600160a01b0316826001600160a01b03167f8c5be1e5ebec7d5bd14f71427d1e84f3dd0314"
  "c0f7b2291e5b200ac8c7c3b92560405160405180910390a45b505b50505f90815260046020526040902080546001600160a01b0319166001600160a0"
  "1b0392909216919091179055565b610b1c838383610c62565b610454576001600160a01b038316610b4a57604051637e27328960e01b815260048101"
  "8290526024016103d1565b60405163177e802f60e01b81526001600160a01b0383166004820152602481018290526044016103d1565b610b7f838361"
  "0cc6565b6104545f848484610857565b5f8072184f03e93ff9f4daa797ed6e38ed64bf6a1f0160401b8310610bc95772184f03e93ff9f4daa797ed6e"
  "38ed64bf6a1f0160401b830492506040015b6d04ee2d6d415b85acef81000000008310610bf5576d04ee2d6d415b85acef8100000000830492506020"
  "015b662386f26fc100008310610c1357662386f26fc10000830492506010015b6305f5e1008310610c2b576305f5e100830492506008015b61271083"
  "10610c3f57612710830492506004015b60648310610c51576064830492506002015b600a83106102d25760010192915050565b5f6001600160a01b03"
  "831615801590610cbe5750826001600160a01b0316846001600160a01b03161480610c9b5750610c9b8484610581565b80610cbe57505f8281526004"
  "60205260409020546001600160a01b038481169116145b949350505050565b6001600160a01b038216610cef57604051633250574960e11b81525f60"
  "048201526024016103d1565b5f610cfb83835f610630565b90506001600160a01b03811615610454576040516339e3563760e11b81525f6004820152"
  "6024016103d1565b6001600160e01b0319811681146105e8575f80fd5b5f60208284031215610d4c575f80fd5b813561057a81610d27565b5f5b8381"
  "1015610d71578181015183820152602001610d59565b50505f910152565b5f8151808452610d90816020860160208601610d57565b601f01601f1916"
  "9290920160200192915050565b602081525f61057a6020830184610d79565b5f60208284031215610dc6575f80fd5b5035919050565b803560016001"
  "60a01b0381168114610de3575f80fd5b919050565b5f8060408385031215610df9575f80fd5b610e0283610dcd565b94602093909301359350505056"
  "5b5f805f60608486031215610e22575f80fd5b610e2b84610dcd565b9250610e3960208501610dcd565b929592945050506040919091013590565b5f"
  "60208284031215610e5a575f80fd5b61057a82610dcd565b5f8060408385031215610e74575f80fd5b610e7d83610dcd565b91506020830135801515"
  "8114610e91575f80fd5b809150509250929050565b634e487b7160e01b5f52604160045260245ffd5b5f805f8060808587031215610ec3575f80fd5b"
  "610ecc85610dcd565b9350610eda60208601610dcd565b925060408501359150606085013567ffffffffffffffff811115610efc575f80fd5b850160"
  "1f81018713610f0c575f80fd5b803567ffffffffffffffff811115610f2657610f26610e9c565b604051601f8201601f19908116603f0116810167ff"
  "ffffffffffffff81118282101715610f5557610f55610e9c565b604052818152828201602001891015610f6c575f80fd5b816020840160208301375f"
  "6020838301015280935050505092959194509250565b5f8060408385031215610f9e575f80fd5b610fa783610dcd565b9150610fb560208401610dcd"
  "565b90509250929050565b600181811c90821680610fd257607f821691505b602082108103610ff057634e487b7160e01b5f52602260045260245ffd"
  "5b50919050565b5f8351611007818460208801610d57565b83519083019061101b818360208801610d57565b01949350505050565b6001600160a01b"
  "03858116825284166020820152604081018390526080606082018190525f9061105690830184610d79565b9695505050505050565b5f602082840312"
  "15611070575f80fd5b815161057a81610d2756fea2646970667358221220f6578f6f95cd7ee215d7f237c17285b6ab9e6513944d48af0f86248ef45e"
  "c9cf64736f6c634300081a0033");

Bytes zero() { return Bytes(32, 0); }
Bytes ones() { return Bytes(32, 0xff); }

Bytes with(std::initializer_list<std::pair<size_t, uint8_t>> bytes) {
  Bytes result(32, 0);
  for (const auto& [index, value] : bytes) result[index] = value;
  return result;
}

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i) result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

Bytes lowTwenty(uint8_t value) {
  Bytes result(32, 0);
  for (size_t i = 12; i < 32; ++i) result[i] = value;
  return result;
}

Bytes addressWord(const Address& address) {
  Bytes result(12, 0);
  result.insert(result.end(), address.begin(), address.end());
  return result;
}

Bytes call(const char* selector, std::initializer_list<Bytes> words) {
  Bytes result = Hex::toBytes(selector);
  for (const Bytes& part : words) result.insert(result.end(), part.begin(), part.end());
  return result;
}

struct Row {
  std::string name;
  Bytes word;
};

// The table words (validity is NOT given here: it is what the two
// decoders are compared on), plus value-distinguishing valid words.
std::vector<Row> boolRows() {
  return {
    {"bool 0", zero()}, {"bool 1", word(1)}, {"bool 2", word(2)}, {"bool 0x100", word(0x100)},
    {"bool 0x101", word(0x101)}, {"bool high byte set, low byte 1", with({{0, 0x80}, {31, 1}})},
    {"bool high byte set, low byte 0", with({{0, 0x01}})}, {"bool 0xff", word(0xff)},
    {"bool all ones", ones()},
  };
}

std::vector<Row> addressRows() {
  return {
    {"address zero", zero()}, {"address low 20 bytes ff", lowTwenty(0xff)},
    {"address low 20 bytes 0x42", lowTwenty(0x42)},
    {"address byte 0 nonzero", with({{0, 1}})}, {"address byte 11 nonzero", with({{11, 1}, {31, 7}})},
    {"address byte 11 nonzero, low 20 bytes ff", [] { Bytes w = lowTwenty(0xff); w[11] = 1; return w; }()},
    {"address all ones", ones()},
  };
}

std::vector<Row> bytes4Rows() {
  return {
    {"bytes4 zero", zero()}, {"bytes4 deadbeef", with({{0, 0xde}, {1, 0xad}, {2, 0xbe}, {3, 0xef}})},
    {"bytes4 ERC721 interface id", with({{0, 0x80}, {1, 0xac}, {2, 0x58}, {3, 0xcd}})},
    {"bytes4 ERC165 interface id", with({{0, 0x01}, {1, 0xff}, {2, 0xc9}, {3, 0xa7}})},
    {"bytes4 padding byte 4 nonzero", with({{0, 0xde}, {4, 1}})},
    {"bytes4 ERC721 id with padding byte 31 nonzero", with({{0, 0x80}, {1, 0xac}, {2, 0x58}, {3, 0xcd}, {31, 1}})},
    {"bytes4 padding byte 31 nonzero", with({{31, 1}})}, {"bytes4 all ones", ones()},
  };
}

// Outcome of one EVM call: whether the Solidity ABI decoder accepted the
// calldata, and the return data (or revert data from the function body).
struct EvmOutcome {
  bool abiAccepted;
  Bytes output;
};

EvmOutcome evmCall(SDKTestSuite& sdk, const Address& to, const Bytes& calldata) {
  Gas gas(10'000'000);
  // FromField keeps a view, so the sender must outlive the message.
  const Address owner = sdk.getChainOwnerAccount().address;
  EncodedCallMessage msg(owner, to, gas, uint256_t(0), calldata);
  try {
    Bytes output = sdk.getState().ethCall(msg, std::nullopt);
    return {true, std::move(output)};
  } catch (const VMExecutionError& error) {
    // ABI coder v2 decoding failures revert with no data. A revert from the
    // function body after successful decoding carries a custom error.
    INFO("revert code " << error.code() << ": " << std::string(error.message()));
    return {!error.data().empty(), Bytes(error.data())};
  }
}

// BDK's decision for one word: decoded value, or rejection (nullopt). The
// three entry points must agree with each other and with Solidity.
template <typename T> std::optional<T> bdkDecode(const Bytes& data, std::optional<int64_t> height) {
  try {
    if (height) return std::get<0>(ABI::Decoder::decodeDataAtHeight<T>(data, *height));
    return std::get<0>(ABI::Decoder::decodeData<T>(data));
  } catch (const std::invalid_argument&) {
    return std::nullopt;
  }
}

template <typename T> std::optional<T> bdkAgreed(const Bytes& data) {
  const auto at10 = bdkDecode<T>(data, int64_t(10));
  const auto at11 = bdkDecode<T>(data, int64_t(11));
  const auto byDefault = bdkDecode<T>(data, std::nullopt);
  REQUIRE(at10.has_value() == at11.has_value());
  REQUIRE(at10.has_value() == byDefault.has_value());
  if (at10) {
    REQUIRE(*at10 == *at11);
    REQUIRE(*at10 == *byDefault);
  }
  return at10;
}

bool decodedBool(const Bytes& output) { return std::get<0>(ABI::Decoder::decodeData<bool>(output)); }

struct Fixture {
  SDKTestSuite& sdk;
  Address nft;
  Address owner;
  Address approvedOperator;
  size_t comparisons = 0;
  size_t rejections = 0;

  void boolTable() {
    // setApprovalForAll(operator, word) as an EVM simulation from the owner.
    // An accepted bool runs the body (no revert); the value it acted on is
    // shown by the persisted transactions in the test case below.
    for (const Row& row : boolRows()) {
      INFO(row.name);
      const auto bdk = bdkAgreed<bool>(row.word);
      const EvmOutcome evm = evmCall(sdk, nft, call("0xa22cb465", {addressWord(approvedOperator), row.word}));
      REQUIRE(evm.abiAccepted == bdk.has_value());
      if (evm.abiAccepted) REQUIRE(evm.output.empty());
      ++comparisons;
      if (!bdk) ++rejections;
    }
  }

  void addressTable() {
    // isApprovedForAll(owner, word): true exactly when the operator Solidity
    // decoded is the one the owner approved (low 20 bytes ff).
    for (const Row& row : addressRows()) {
      INFO(row.name);
      const auto bdk = bdkAgreed<Address>(row.word);
      const EvmOutcome evm = evmCall(sdk, nft, call("0xe985e9c5", {addressWord(owner), row.word}));
      REQUIRE(evm.abiAccepted == bdk.has_value());
      if (evm.abiAccepted) REQUIRE(decodedBool(evm.output) == (*bdk == approvedOperator));
      ++comparisons;
      if (!bdk) ++rejections;
      // The same word in the owner slot, with the approved operator second.
      const EvmOutcome asOwner = evmCall(sdk, nft, call("0xe985e9c5", {row.word, addressWord(approvedOperator)}));
      REQUIRE(asOwner.abiAccepted == bdk.has_value());
      if (asOwner.abiAccepted) REQUIRE(decodedBool(asOwner.output) == (*bdk == owner));
      ++comparisons;
      // setApprovalForAll(word, true): decoding succeeds for a canonical word;
      // OpenZeppelin's body then rejects only the zero operator with a custom
      // error (nonempty revert data), which is not an ABI rejection.
      const EvmOutcome asOperator = evmCall(sdk, nft, call("0xa22cb465", {row.word, word(1)}));
      REQUIRE(asOperator.abiAccepted == bdk.has_value());
      ++comparisons;
    }
  }

  void bytes4Table() {
    // supportsInterface(word): true exactly for the ERC165, ERC721 and
    // ERC721Metadata interface ids of the value BDK decoded.
    for (const Row& row : bytes4Rows()) {
      INFO(row.name);
      const auto bdk = bdkAgreed<Bytes4>(row.word);
      const EvmOutcome evm = evmCall(sdk, nft, call("0x01ffc9a7", {row.word}));
      REQUIRE(evm.abiAccepted == bdk.has_value());
      if (evm.abiAccepted) {
        const Bytes id(bdk->begin(), bdk->end());
        const bool supported = id == Hex::toBytes("0x01ffc9a7") || id == Hex::toBytes("0x80ac58cd") ||
                               id == Hex::toBytes("0x5b5e139f");
        REQUIRE(decodedBool(evm.output) == supported);
      }
      ++comparisons;
      if (!bdk) ++rejections;
    }
  }
};

} // namespace

TEST_CASE("Scalar words agree with a compiled Solidity ABI coder v2 decoder",
          "[regression][abi-scalar-solc]") {
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testAbiScalarSolc");
  const Address owner = sdk.getChainOwnerAccount().address;
  const Address nft = sdk.deployBytecode(rareNftCreationCode);
  const Address approvedOperator(Bytes(20, 0xff));
  Fixture fixture{sdk, nft, owner, approvedOperator};

  // The ERC165/721 surface is live: canonical calls are accepted.
  REQUIRE(decodedBool(evmCall(sdk, nft, call("0x01ffc9a7", {with({{0, 0x80}, {1, 0xac}, {2, 0x58}, {3, 0xcd}})})).output));

  // Persisted transactions: the bool value Solidity acted on equals BDK's.
  // Approve the ff operator (word 1), then set and clear a second operator
  // (words 1 and 0) and read each state back.
  const Address second(Bytes(20, 0x42));
  for (const auto& [operatorAddress, value] : std::vector<std::pair<Address, uint64_t>>{
         {approvedOperator, 1}, {second, 1}, {second, 0}}) {
    const auto decoded = bdkAgreed<bool>(word(value));
    REQUIRE(decoded.has_value());
    sdk.advanceChain(std::vector<TxBlock>{sdk.createNewTx(
      sdk.getChainOwnerAccount(), nft, 0, call("0xa22cb465", {addressWord(operatorAddress), word(value)}))});
    const EvmOutcome read = evmCall(sdk, nft, call("0xe985e9c5", {addressWord(owner), addressWord(operatorAddress)}));
    REQUIRE(read.abiAccepted);
    REQUIRE(decodedBool(read.output) == *decoded);
  }

  // The SDK chain height after setup is not fixed (it was 14 in one release
  // run and at most 10 in an ASan run), so the first pass runs at whatever
  // height setup reached and the second after advancing past height 11. The
  // Solidity decoder is height-independent bytecode; BDK's height 10 and 11
  // rules are applied explicitly by bdkAgreed in both passes.
  for (const bool afterActivation : {false, true}) {
    if (afterActivation) {
      while (sdk.getState().getHeight() <= 11) sdk.advanceChain();
      REQUIRE(sdk.getState().getHeight() > 10);
    }
    std::cout << "ABI-SCALAR table pass at chain height " << sdk.getState().getHeight() << std::endl;
    INFO("chain height " << sdk.getState().getHeight());
    fixture.comparisons = 0;
    fixture.rejections = 0;
    fixture.boolTable();
    fixture.addressTable();
    fixture.bytes4Table();
    // 9 bool + 3 x 7 address + 8 bytes4 comparisons; 7 + 4 + 4 rejected words.
    REQUIRE(fixture.comparisons == 9 + 21 + 8);
    REQUIRE(fixture.rejections == 7 + 4 + 4);
  }
}
