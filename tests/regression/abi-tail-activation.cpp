#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"

#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace {
using Element = std::tuple<uint256_t, Bytes>;

class TailProbe final : public DynamicContract {
public:
  TailProbe() : DynamicContract("AbiTailProbe", Address{}, Address{}, 1) {
    registerMemberFunctions(std::make_tuple(
      "inspect", &TailProbe::inspect, FunctionTypes::NonPayable, this));
  }

  uint64_t inspect(const std::vector<Element>& values) { return values.size(); }
};
}

TEST_CASE("Native ABI calldata keeps truncated nonzero tails legacy at 10 and rejects at 11",
          "[regression][abi-tail-activation]") {
  const std::vector<Element> values{{uint256_t(1), Bytes{0xaa}}};
  const BytesArr<4> selector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<std::vector<Element>>("inspect").value);
  Bytes valid(selector.begin(), selector.end());
  const Bytes args = ABI::Encoder::encodeData(values);
  valid.insert(valid.end(), args.begin(), args.end());
  Bytes truncated = valid;
  truncated.resize(truncated.size() - 17); // The one data byte remains; the final word does not.
  using StringValues = std::vector<std::tuple<uint256_t, std::string>>;
  const StringValues stringValues{{uint256_t(2), "Z"}};
  const Bytes validString = ABI::Encoder::encodeData(stringValues);
  Bytes truncatedString = validString;
  truncatedString.resize(truncatedString.size() - 17);

  const auto root = SDKTestSuite::createTestDumpPath("abi-tail-activation");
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
    TailProbe probe;
    auto invoke = [&](const Bytes& input) {
      evmc_message message{};
      message.input_data = input.data();
      message.input_size = input.size();
      message.gas = 1'000'000;
      return probe.evmEthCall(message, &host);
    };
    REQUIRE(invoke(valid) == ABI::Encoder::encodeData(uint64_t(1)));
    if (height == 10) {
      REQUIRE(invoke(truncated) == ABI::Encoder::encodeData(uint64_t(1)));
      REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<StringValues>(
        truncatedString, height)) == stringValues);
    } else {
      REQUIRE_THROWS_AS(invoke(truncated), std::length_error);
      REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<StringValues>(
        truncatedString, height)), std::length_error);
    }
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<StringValues>(
      validString, height)) == stringValues);
  }
}
