#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <memory>
#include <stdexcept>

namespace {
Bytes positiveLimit(bool overflow) {
  Bytes word(32, 0);
  word[15] = overflow ? 0x80 : 0x7f;
  if (!overflow)
    std::fill(word.begin() + 16, word.end(), 0xff);
  return word;
}

Bytes negativeLimit(bool underflow) {
  Bytes word(32, 0xff);
  word[15] = underflow ? 0x7f : 0x80;
  if (!underflow)
    std::fill(word.begin() + 16, word.end(), 0);
  return word;
}

class ScalarProbe final : public DynamicContract {
public:
  ScalarProbe() : DynamicContract("AbiSignedScalarProbe", Address{}, Address{}, 1) {
    registerMemberFunctions(
      std::make_tuple("inspectSigned", &ScalarProbe::inspectSigned,
                      FunctionTypes::NonPayable, this),
      std::make_tuple("inspectUnsigned", &ScalarProbe::inspectUnsigned,
                      FunctionTypes::NonPayable, this),
      std::make_tuple("inspectScalars", &ScalarProbe::inspectScalars,
                      FunctionTypes::NonPayable, this));
  }
  uint64_t inspectSigned(const int136_t&) { ++calls; return 1; }
  uint64_t inspectUnsigned(uint8_t) { ++calls; return 1; }
  uint64_t inspectScalars(bool, const Address&, const Bytes4&) { ++calls; return 1; }
  uint64_t calls = 0;
};
} // namespace

TEST_CASE("ABI int136 rejects values outside its signed domain at height 11",
          "[regression][abi-signed-domain]") {
  const int256_t threshold = int256_t(1) << 135;
  SECTION("positive 2^135 is outside int136") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<int136_t>(positiveLimit(false), 11))
            == static_cast<int136_t>(threshold - 1));
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<int136_t>(positiveLimit(true), 10));
    REQUIRE_THROWS_AS(ABI::Decoder::decodeDataAtHeight<int136_t>(positiveLimit(true), 11),
                      std::invalid_argument);
  }
  SECTION("negative -2^135-1 is outside int136") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<int136_t>(negativeLimit(false), 11))
            == static_cast<int136_t>(-threshold));
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<int136_t>(negativeLimit(true), 10));
    REQUIRE_THROWS_AS(ABI::Decoder::decodeDataAtHeight<int136_t>(negativeLimit(true), 11),
                      std::invalid_argument);
  }
}

TEST_CASE("Native ABI scalar admission uses canonical words at heights 10 and 11",
          "[regression][abi-scalar-admitted]") {
  const auto root = SDKTestSuite::createTestDumpPath("abi-scalar-admitted");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;

  const auto signedSelector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<int136_t>("inspectSigned").value);
  const auto scalarSelector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<bool, Address, Bytes4>("inspectScalars").value);
  const auto unsignedSelector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<uint8_t>("inspectUnsigned").value);
  const auto signedCall = [&](const Bytes& word) {
    Bytes input(signedSelector.begin(), signedSelector.end());
    Utils::appendBytes(input, word);
    return input;
  };
  Bytes validScalars(scalarSelector.begin(), scalarSelector.end());
  const Bytes args = ABI::Encoder::encodeData(true, Address{}, Bytes4{});
  Utils::appendBytes(validScalars, args);
  Bytes validUnsigned(unsignedSelector.begin(), unsignedSelector.end());
  Bytes unsignedWord(32, 0);
  unsignedWord.back() = 255;
  Utils::appendBytes(validUnsigned, unsignedWord);
  Bytes overflowingUnsigned(unsignedSelector.begin(), unsignedSelector.end());
  unsignedWord[30] = 1;
  unsignedWord[31] = 0;
  Utils::appendBytes(overflowingUnsigned, unsignedWord);

  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    auto context = ExecutionContext::Builder()
      .storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
      .blockGasLimit(1'000'000).blockNumber(height).blockTimestamp(height).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    ScalarProbe probe;
    const auto invoke = [&](const Bytes& input) {
      evmc_message message{};
      message.input_data = input.data();
      message.input_size = input.size();
      message.gas = 1'000'000;
      return probe.evmEthCall(message, &host);
    };
    const Bytes one = ABI::Encoder::encodeData(uint64_t(1));
    REQUIRE(invoke(validScalars) == one);
    REQUIRE(invoke(signedCall(positiveLimit(false))) == one);
    REQUIRE(invoke(signedCall(negativeLimit(false))) == one);
    REQUIRE(probe.calls == 3);

    for (const size_t byte : {size_t(4 + 31), size_t(4),
                              size_t(4 + 32), size_t(4 + 64 + 4)}) {
      Bytes malformed = validScalars;
      malformed[byte] = byte == 4 + 31 ? 2 : 1;
      REQUIRE_THROWS_AS(invoke(malformed), std::invalid_argument);
      REQUIRE(probe.calls == 3);
    }
    if (height == 10) {
      REQUIRE(invoke(signedCall(positiveLimit(true))) == one);
      REQUIRE(invoke(signedCall(negativeLimit(true))) == one);
      REQUIRE(probe.calls == 5);
    } else {
      REQUIRE_THROWS_AS(invoke(signedCall(positiveLimit(true))), std::invalid_argument);
      REQUIRE_THROWS_AS(invoke(signedCall(negativeLimit(true))), std::invalid_argument);
      REQUIRE(probe.calls == 3);
    }
    const uint64_t beforeUnsigned = probe.calls;
    REQUIRE(invoke(validUnsigned) == one);
    REQUIRE(probe.calls == beforeUnsigned + 1);
    if (height == 10) {
      REQUIRE(invoke(overflowingUnsigned) == one);
      REQUIRE(probe.calls == beforeUnsigned + 2);
    } else {
      REQUIRE_THROWS_AS(invoke(overflowingUnsigned), std::invalid_argument);
      REQUIRE(probe.calls == beforeUnsigned + 1);
    }
  }
}
