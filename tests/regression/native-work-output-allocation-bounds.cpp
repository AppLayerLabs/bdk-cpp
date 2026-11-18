#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"

#include "../sdktestsuite.hpp"

#include <memory>
#include <tuple>
#include <vector>

namespace {

constexpr Address owner = bytes::hex("0x000000000000000000000000000000000000d701");
constexpr Address native = bytes::hex("0x000000000000000000000000000000000000d702");
constexpr uint64_t startingGas = 100'000;
constexpr uint64_t coarseCharge = 22'000;

struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

class NativePolicyProbe final : public DynamicContract {
public:
  using EmptyItems = std::vector<std::tuple<>>;

  NativePolicyProbe() : DynamicContract("NativePolicyProbe", native, owner, uint64_t(42)) {
    registerContractFunctions();
  }

  Bytes makeOutput(uint64_t size) const { return Bytes(size, 0x41); }

  uint64_t countItems(const EmptyItems& items) {
    ++countCalls;
    return items.size();
  }

  unsigned countCalls = 0;

private:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("makeOutput", &NativePolicyProbe::makeOutput, FunctionTypes::View, this),
      std::make_tuple("countItems", &NativePolicyProbe::countItems, FunctionTypes::NonPayable, this));
  }
};

Bytes calldata(Functor selector, const Bytes& arguments) {
  auto data = UintConv::uint32ToBytes(selector.value);
  Bytes result(data.begin(), data.end());
  result.insert(result.end(), arguments.begin(), arguments.end());
  return result;
}

} // namespace

TEST_CASE("Registered native calls retain their coarse gas charge and shared ABI budget",
          "[regression][native-resource-policy]") {
  const auto height = GENERATE(10, 11);
  CAPTURE(height);
  const auto path = SDKTestSuite::createTestDumpPath("nativeResourcePolicy");
  OfflineChain chain(SDKTestSuite::getOptionsForTest(path), path);
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  auto context = ExecutionContext::Builder().storage(slots).accounts(accounts)
    .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
    .blockNumber(height).blockTimestamp(0).txIndex(0).blockCoinbase(Address{})
    .txOrigin(owner).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(42))
    .txGasPrice(uint256_t(2'500'000'000)).build();
  context.createAccount(owner).setBalance(1);
  auto probe = std::make_unique<NativePolicyProbe>();
  const auto* probeState = probe.get();
  context.addContract(native, std::move(probe));
  context.commit();

  const auto call = [&](const Bytes& input, Gas& gas) {
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    EncodedCallMessage message(owner, native, gas, uint256_t(0), input);
    return host.execute(message);
  };

  const auto output = ABI::FunctorEncoder::encode<uint64_t>("makeOutput");
  for (const uint64_t size : {uint64_t(8), uint64_t(4096)}) {
    Gas gas(startingGas);
    const auto result = call(calldata(output, ABI::Encoder::encodeData(size)), gas);
    CHECK(std::get<0>(ABI::Decoder::decodeData<Bytes>(result)) == Bytes(size, 0x41));
    CHECK(static_cast<uint64_t>(gas) == startingGas - coarseCharge);
    CHECK(context.messageFrameDepth() == 0);
  }

  // A vector of empty tuples contributes two ABI words. The existing byte
  // budget allows 16,896 logical bytes and charges 32 per vector element.
  const auto count = ABI::FunctorEncoder::encode<NativePolicyProbe::EmptyItems>("countItems");
  const auto atBudget = ABI::Encoder::encodeData(NativePolicyProbe::EmptyItems(528));
  const auto overBudget = ABI::Encoder::encodeData(NativePolicyProbe::EmptyItems(529));
  REQUIRE(atBudget.size() == 64);
  REQUIRE(overBudget.size() == 64);

  Gas accepted(startingGas);
  const auto result = call(calldata(count, atBudget), accepted);
  CHECK(std::get<0>(ABI::Decoder::decodeData<uint64_t>(result)) == 528);
  CHECK(static_cast<uint64_t>(accepted) == startingGas - coarseCharge);
  CHECK(probeState->countCalls == 1);

  Gas rejected(startingGas);
  CHECK_THROWS_WITH(call(calldata(count, overBudget), rejected),
                    Catch::Matchers::ContainsSubstring("ABI cumulative decode budget exceeded"));
  CHECK(probeState->countCalls == 1);
  CHECK(context.messageFrameDepth() == 0);
}
