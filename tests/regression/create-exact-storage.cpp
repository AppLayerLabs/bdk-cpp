/*
Copyright (c) [2023-2024] [AppLayer Developers]
Distributed under the MIT License.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "evmone/evmone.h"
#include "contract/common.h"
#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/evmcontractexecutor.h"
#include "bytes/hex.h"
#include "core/blockchain.h"
#include "utils/uintconv.h"

#include "../sdktestsuite.hpp"

#include <filesystem>
#include <memory>
#include <tuple>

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

// A test-only native target whose constructor must never run on a collision.
class PretransferProbe final : public BaseContract {
public:
  using ConstructorArguments = std::tuple<>;
  inline static unsigned constructionCount = 0;

  PretransferProbe(const Address& self, const Address& creator, const uint64_t& chainId)
    : BaseContract("PretransferProbe", self, creator, chainId) {
    ++constructionCount;
  }

  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<PretransferProbe>({});
  }
};

struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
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

TEST_CASE("Recognized native creation collision precedes an unaffordable manager transfer",
          "[unit][contract][create-exact-storage-pretransfer]") {
  using namespace TCreateExactStorage;
  const std::string root = SDKTestSuite::createTestDumpPath("createExactStoragePretransfer");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  OfflineChain chain(options, "create-exact-storage-pretransfer");
  CreateContractFuncsType createFuncs;
  Fixture fixture;
  PretransferProbe::registerContract();
  ContractFactory::addAllContractFuncs<std::tuple<PretransferProbe>>(createFuncs);
  REQUIRE(createFuncs.size() == 1);

  const Address creator = bytes::hex("0x5800000000000000000000000000000000000001");
  const Address manager = ProtocolContractAddresses.at("ContractManager");
  const Address destination = generateContractAddress(uint64_t(0), creator);
  const Hash slot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash word = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000001");
  fixture.accounts.emplace(creator, Account(5, 0));
  fixture.accounts.emplace(manager, Account(0, 1));
  fixture.accounts.at(manager)->contractType = ContractType::CPP;
  fixture.contracts.emplace(manager,
    std::make_unique<ContractManager>(fixture.contracts, createFuncs, options));
  BaseContract* const originalManager = fixture.contracts.at(manager).get();
  fixture.storage.emplace(StorageKeyView(destination, slot), word);

  const std::string signature = "createNew" +
    Utils::getRealTypeName<PretransferProbe>() + "Contract()";
  const Hash selectorHash = Utils::sha3(Utils::create_view_span(signature));
  CHECK(createFuncs.begin()->first.value == UintConv::bytesToUint32(selectorHash.view(0, 4)));
  const Bytes input(selectorHash.begin(), selectorHash.begin() + 4);
  const Bytes creatorBefore = fixture.accounts.at(creator)->serialize();
  const Bytes managerBefore = fixture.accounts.at(manager)->serialize();
  const unsigned constructorBefore = PretransferProbe::constructionCount;
  REQUIRE_FALSE(fixture.accounts.contains(destination));
  REQUIRE(fixture.accounts.at(creator)->balance == uint256_t(5));

  ContractHost host(fixture.vm.get(), chain.storage(), Hash{}, fixture.context);
  Gas gas(1'000'000);
  EncodedCallMessage msg(creator, manager, gas, uint256_t(17), input);
  // The old order throws "insufficient funds" before the manager can inspect
  // the occupied derived address. The required order reports the collision.
  CHECK_THROWS_WITH(host.execute(msg),
    Catch::Matchers::ContainsSubstring("creation destination collides"));
  CHECK(fixture.accounts.size() == 2);
  CHECK_FALSE(fixture.accounts.contains(destination));
  CHECK(fixture.accounts.at(creator)->serialize() == creatorBefore);
  CHECK(fixture.accounts.at(manager)->serialize() == managerBefore);
  CHECK(fixture.storage.size() == 1);
  CHECK(fixture.storage.at(StorageKeyView(destination, slot)) == word);
  CHECK(fixture.contracts.size() == 1);
  CHECK(fixture.contracts.at(manager).get() == originalManager);
  CHECK(fixture.code.empty());
  CHECK(fixture.context.getEvents().empty());
  CHECK(PretransferProbe::constructionCount == constructorBefore);
}
