#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

void append(Bytes& target, const Bytes& part) {
  Utils::appendBytes(target, part);
}

// A one-element vector of (uint256,dynamic value). The vector element begins
// after its 32-byte offset head; the dynamic value begins after its tuple's
// two-word head. The final data word contains the independent value 'A'.
Bytes literal() {
  Bytes result = word(32); // Root points to vector.
  append(result, word(1)); // One element.
  append(result, word(32)); // Element follows its offset head.
  append(result, word(7)); // Tuple's first member.
  append(result, word(64)); // Dynamic tail follows the tuple head.
  append(result, word(1)); // One data byte.
  Bytes data(32, 0);
  data[0] = 'A';
  append(result, data);
  return result;
}

using Element = std::tuple<uint256_t, Bytes>;
class HeadProbe final : public DynamicContract {
public:
  HeadProbe() : DynamicContract("AbiHeadProbe", Address{}, Address{}, 1) {
    registerMemberFunctions(std::make_tuple(
      "inspect", &HeadProbe::inspect, FunctionTypes::NonPayable, this));
  }
  uint64_t inspect(const std::vector<Element>& values) { return values.size(); }
};

} // namespace

TEST_CASE("Recursive ABI dynamic members reject a pointer into their own tuple head",
          "[regression][abi-recursive-overlap]") {
  const Bytes valid = literal();
  SECTION("nested bytes") {
    using Element = std::tuple<uint256_t, Bytes>;
    const auto decoded = ABI::Decoder::decodeData<std::vector<Element>>(valid);
    const std::vector<Element> expected{Element{uint256_t(7), Bytes{'A'}}};
    REQUIRE(std::get<0>(decoded) == expected);
    Bytes overlapping = valid;
    overlapping[4 * 32 + 31] = 32; // Points to the tuple's own bytes-offset word.
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 10));
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      valid, 11)) == expected);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 11)), std::length_error);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<Element>>(overlapping),
                      std::length_error);
  }
  SECTION("nested string") {
    using Element = std::tuple<uint256_t, std::string>;
    const auto decoded = ABI::Decoder::decodeData<std::vector<Element>>(valid);
    const std::vector<Element> expected{Element{uint256_t(7), "A"}};
    REQUIRE(std::get<0>(decoded) == expected);
    Bytes overlapping = valid;
    overlapping[4 * 32 + 31] = 32;
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 10));
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      valid, 11)) == expected);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 11)), std::length_error);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<Element>>(overlapping),
                      std::length_error);
  }
}

TEST_CASE("ABI head offsets respect a nonzero top-level index",
          "[regression][abi-head]") {
  Bytes valid(32, 0xee); // Calldata prefix outside the argument frame.
  append(valid, word(7));
  append(valid, word(96)); // Absolute tail after prefix and two head words.
  append(valid, word(1));
  Bytes data(32, 0);
  data[0] = 'A';
  append(valid, data);
  const auto decoded = ABI::Decoder::decodeDataAtHeight<uint256_t, Bytes>(valid, 11, 32);
  REQUIRE(std::get<0>(decoded) == uint256_t(7));
  REQUIRE(std::get<1>(decoded) == Bytes{'A'});

  Bytes overlapping = valid;
  overlapping[2 * 32 + 31] = 32; // Points back to the scalar head word.
  REQUIRE_NOTHROW((ABI::Decoder::decodeDataAtHeight<uint256_t, Bytes>(
    overlapping, 10, 32)));
  REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<uint256_t, Bytes>(
    overlapping, 11, 32)), std::length_error);
}

TEST_CASE("Native admitted nested ABI head overlap keeps height 10 and rejects at 11",
          "[regression][abi-head]") {
  const Bytes args = literal();
  const BytesArr<4> selector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<std::vector<Element>>("inspect").value);
  Bytes valid(selector.begin(), selector.end());
  append(valid, args);
  Bytes overlapping = valid;
  overlapping[4 + 4 * 32 + 31] = 32;

  const auto root = SDKTestSuite::createTestDumpPath("abi-head-admitted");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    auto context = ExecutionContext::Builder()
      .storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
      .blockGasLimit(1'000'000).blockNumber(height).blockTimestamp(height).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    HeadProbe probe;
    const auto invoke = [&](const Bytes& input) {
      evmc_message message{};
      message.input_data = input.data();
      message.input_size = input.size();
      message.gas = 1'000'000;
      return probe.evmEthCall(message, &host);
    };
    REQUIRE(invoke(valid) == ABI::Encoder::encodeData(uint64_t(1)));
    if (height == 10)
      REQUIRE(invoke(overlapping) == ABI::Encoder::encodeData(uint64_t(1)));
    else
      REQUIRE_THROWS_AS(invoke(overlapping), std::length_error);
  }
}
