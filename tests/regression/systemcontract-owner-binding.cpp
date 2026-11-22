#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>

TEST_CASE("A host-bound SafeUint requires registration after activation",
          "[regression][disabled-registration-edge]") {
  const auto root = SDKTestSuite::createTestDumpPath("disabledRegistrationEdge");
  const auto options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, "disabled-registration-edge");
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  const Address origin = SDKTestSuite::chainOwnerAccount().address;
  DynamicContract owner("B01DisabledRegistrationProbe", Address{}, origin, uint64_t(1));
  SafeUint64_t value(&owner, uint64_t(7));
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  const auto contextAt = [&](int64_t height) {
    return ExecutionContext::Builder().accounts(accounts).storage(slots)
      .storageOccupancy(occupancy).contracts(contracts).evmContracts(evmContracts)
      .blockNumber(height).blockTimestamp(0).txIndex(0).blockCoinbase(Address{})
      .txOrigin(origin).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1))
      .txGasPrice(uint256_t(0)).blockGasLimit(1'000'000).build();
  };

  {
    auto context = contextAt(10);
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    owner.withHost(&host, [&] {
      REQUIRE_NOTHROW(value += uint64_t(5));
      REQUIRE(value.get() == 12);
    });
  }
  value.commit();
  REQUIRE(value.get() == 12);

  {
    auto context = contextAt(11);
    ContractHost host(vm.get(), chain.storage(), Hash{}, context,
                      ContractHost::ExecutionMode::Simulation);
    owner.withHost(&host, [&] {
      CHECK_THROWS_AS(value += uint64_t(5), std::logic_error);
      REQUIRE(value.get() == 12);

      REQUIRE_NOTHROW(value.enableRegister());
      REQUIRE_NOTHROW(value += uint64_t(5));
      REQUIRE(value.get() == 17);
    });
    host.finalize(ContractHost::Outcome::DiscardSimulation);
  }
  CHECK(value.get() == 12);
}
