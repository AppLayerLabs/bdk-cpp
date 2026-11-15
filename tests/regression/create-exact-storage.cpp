/*
Copyright (c) [2023-2024] [AppLayer Developers]
Distributed under the MIT License.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "evmone/evmone.h"
#include "contract/common.h"
#include "contract/evmcontractexecutor.h"
#include "bytes/hex.h"

#include <memory>

namespace TCreateExactStorage {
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

TEST_CASE("CREATE entry rejects sparse storage in an absent account before initcode",
          "[unit][contract][create-exact-storage-entry]") {
  using namespace TCreateExactStorage;
  const Address creator = bytes::hex("0x5000000000000000000000000000000000000001");
  const Bytes revertingInitcode{0x60, 0x00, 0x60, 0x00, 0xfd};
  const Hash highSlot = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000001");
  const Hash highValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000000");

  for (const bool salted : {false, true}) {
    Fixture fixture;
    fixture.accounts.emplace(creator, Account(1000, 3));
    const Hash salt(uint256_t(11));
    const Address destination = salted
      ? generateContractAddress(creator, salt, revertingInitcode)
      : generateContractAddress(uint64_t(3), creator);
    fixture.storage.emplace(StorageKeyView(destination, highSlot), highValue);
    const Bytes creatorBefore = fixture.accounts.at(creator)->serialize();
    const size_t accountCount = fixture.accounts.size();
    const size_t storageCount = fixture.storage.size();
    Gas gas(1'000'000);

    if (salted) {
      EncodedSaltCreateMessage msg(creator, gas, uint256_t(0), revertingInitcode, salt);
      CHECK_THROWS_WITH(fixture.executor.execute(msg), Catch::Matchers::ContainsSubstring("creation destination collides"));
    } else {
      EncodedCreateMessage msg(creator, gas, uint256_t(0), revertingInitcode);
      CHECK_THROWS_WITH(fixture.executor.execute(msg), Catch::Matchers::ContainsSubstring("creation destination collides"));
    }
    CHECK_FALSE(fixture.accounts.contains(destination));
    CHECK(fixture.accounts.size() == accountCount);
    CHECK(fixture.accounts.at(creator)->serialize() == creatorBefore);
    CHECK(fixture.storage.size() == storageCount);
    CHECK(fixture.storage.at(StorageKeyView(destination, highSlot)) == highValue);
    CHECK(fixture.contracts.empty());
    CHECK(fixture.code.empty());
    CHECK(fixture.context.getEvents().empty());
  }
}
