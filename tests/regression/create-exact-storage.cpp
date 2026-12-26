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

#if defined(BDK_EXECUTIONCONTEXT_OCCUPANCY_INDEX)
namespace TCreateIndexedStorage {
struct Fixture {
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context;

  explicit Fixture(ExecutionContext::Storage initial = {})
    : storage(std::move(initial)),
      occupancy(ExecutionContext::buildStorageOccupancy(storage)),
      context(ExecutionContext::Builder()
        .accounts(accounts).storage(storage).storageOccupancy(occupancy)
        .contracts(contracts).evmContracts(code)
        .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(Address{})
        .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0))
        .build()) {}

  void compareWithFullMap(const Address& address) const {
    size_t fullCount = 0;
    for (const auto& [key, value] : storage) {
      if (key.first == address && value != Hash{}) ++fullCount;
    }
    const auto it = occupancy.nonzero.find(address);
    CHECK((it == occupancy.nonzero.end() ? 0 : it->second) == fullCount);
    CHECK(context.inspectCreationDestination(address).storageOccupied == (fullCount != 0));
  }
};
}

TEST_CASE("Indexed occupancy agrees with full-map oracle through nested storage journals",
          "[unit][contract][create-storage-occupancy-journal]") {
  using namespace TCreateIndexedStorage;
  const Address target = bytes::hex("0x01000000000000000000000000000000000000aa");
  const Address otherFirst = bytes::hex("0x02000000000000000000000000000000000000aa");
  const Address otherLast = bytes::hex("0x01000000000000000000000000000000000000ab");
  const Hash highSlot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash highValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000001");
  const Hash secondSlot(uint256_t(12345));
  ExecutionContext::Storage initial;
  initial.emplace(StorageKeyView(target, highSlot), Hash{});
  initial.emplace(StorageKeyView(otherFirst, highSlot), highValue);
  initial.emplace(StorageKeyView(otherLast, secondSlot), highValue);
  for (uint64_t i = 0; i < 4096; ++i) {
    initial.emplace(StorageKeyView(otherFirst, Hash(uint256_t(i + 1000))), Hash(uint256_t(i + 1)));
  }
  Fixture fixture(std::move(initial));
  auto check = [&] {
    fixture.compareWithFullMap(target);
    fixture.compareWithFullMap(otherFirst);
    fixture.compareWithFullMap(otherLast);
    CHECK(fixture.context.debugCreationStorageRowsExamined() == 0);
  };
  check();
  fixture.accounts.emplace(target, Account(100, 0));
  CHECK_FALSE(fixture.context.inspectCreationDestination(target).collision());
  fixture.context.store(target, highSlot, highValue);
  check();
  fixture.context.store(target, highSlot, Hash(uint256_t(7))); // nonzero overwrite
  check();
  {
    auto outer = fixture.context.checkpoint();
    fixture.context.storeStorage(target, secondSlot, highValue);
    check();
    {
      auto inner = fixture.context.checkpoint();
      fixture.context.store(target, highSlot, Hash{});
      check();
      fixture.context.storeStorage(target, secondSlot, Hash{});
      check();
      inner.revert();
    }
    check();
    fixture.context.storeTransient(target, highSlot, highValue);
    check();
    outer.revert();
  }
  check();
  // A committed child remains part of its enclosing journal. Reverting that
  // parent must restore both words and the derived count without allocation.
  const auto beforeNestedCommit = fixture.storage;
  {
    auto outer = fixture.context.checkpoint();
    {
      auto inner = fixture.context.checkpoint();
      fixture.context.storeStorage(target, secondSlot, highValue);
      check();
      fixture.context.store(target, highSlot, Hash{});
      check();
      inner.commit();
    }
    check();
    CHECK(fixture.context.retrieve(target, secondSlot) == highValue);
    CHECK(fixture.context.retrieve(target, highSlot) == Hash{});
    outer.revert();
  }
  check();
  CHECK(fixture.storage == beforeNestedCommit);
  // Both native and EVM same-value writes leave words and occupancy unchanged.
  fixture.context.store(target, highSlot, Hash(uint256_t(7)));
  check();
  CHECK(fixture.storage == beforeNestedCommit);
  fixture.context.storeStorage(target, highSlot, Hash(uint256_t(7)));
  check();
  CHECK(fixture.storage == beforeNestedCommit);
  // The following hooks fail before their named operations. They do not
  // establish behavior for a real allocator throw inside those operations.
  fixture.context.armStorageFault(ExecutionContext::StorageFaultPoint::OriginalMap);
  CHECK_THROWS_AS(fixture.context.storeStorage(target, secondSlot, highValue), std::bad_alloc);
  check();
  fixture.context.armStorageFault(ExecutionContext::StorageFaultPoint::JournalPush);
  CHECK_THROWS_AS(fixture.context.storeStorage(target, secondSlot, highValue), std::bad_alloc);
  check();
  fixture.context.armStorageFault(ExecutionContext::StorageFaultPoint::IndexInsert);
  CHECK_THROWS_AS(fixture.context.storeStorage(target, secondSlot, highValue), std::bad_alloc);
  check();
  fixture.context.armStorageFault(ExecutionContext::StorageFaultPoint::NativeJournalPush);
  CHECK_THROWS_AS(fixture.context.store(target, secondSlot, highValue), std::bad_alloc);
  check();
  fixture.context.armStorageFault(ExecutionContext::StorageFaultPoint::MapAssign);
  CHECK_THROWS_AS(fixture.context.storeStorage(target, secondSlot, highValue), std::bad_alloc);
  check();
  fixture.context.store(target, highSlot, Hash{});
  check();
  {
    auto checkpoint = fixture.context.checkpoint();
    fixture.context.store(target, secondSlot, Hash{});
    CHECK(fixture.storage.contains(StorageKey(target, secondSlot)));
    checkpoint.revert();
    CHECK_FALSE(fixture.storage.contains(StorageKey(target, secondSlot)));
  }
  const std::set<StorageKey> zeroRows{{target, highSlot}};
  fixture.context.commit();
  check();
  CHECK(fixture.occupancy.zeroRows == zeroRows);
  CHECK_FALSE(fixture.context.inspectCreationDestination(target).collision());
  fixture.context.storeStorage(target, highSlot, highValue);
  check();
  fixture.context.revert();
  check();
  CHECK(fixture.occupancy.zeroRows == zeroRows);
}
#endif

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

TEST_CASE("Creation occupancy lookup does not enumerate unrelated persistent rows",
          "[unit][contract][create-storage-occupancy-bounded]") {
  ExecutionContext::Storage storage;
  const Address target = bytes::hex("0x41000000000000000000000000000000000000aa");
  const Address other = bytes::hex("0x31000000000000000000000000000000000000ab");
  for (uint64_t i = 0; i < 4096; ++i) {
    storage.emplace(StorageKeyView(other, Hash(uint256_t(i))), Hash(uint256_t(i + 1)));
  }
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  auto builder = ExecutionContext::Builder()
    .accounts(accounts).storage(storage).contracts(contracts).evmContracts(code)
    .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(Address{})
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0));
#if defined(BDK_EXECUTIONCONTEXT_OCCUPANCY_INDEX)
  auto occupancy = ExecutionContext::buildStorageOccupancy(storage);
  builder.storageOccupancy(occupancy);
#endif
  auto context = builder.build();
  CHECK_FALSE(context.inspectCreationDestination(target).storageOccupied);
  // Observable row work, independent of machine speed or map iteration order.
  CHECK(context.debugCreationStorageRowsExamined() == 0);
}

#include <chrono>
#include <iostream>
#include <sys/resource.h>

// This case is byte-identical for the old code and the code with the storage index.
// The feature marker selects the production index only when that API exists.
TEST_CASE("Creation admission resource comparison on identical persistent rows",
          "[unit][contract][create-storage-occupancy-resource]") {
  using Storage = ExecutionContext::Storage;
  constexpr uint64_t rows = 8192;
  constexpr uint64_t attempts = 10000;
  const Address target = bytes::hex("0x41000000000000000000000000000000000000aa");
  const Address other = bytes::hex("0x31000000000000000000000000000000000000ab");
  const Hash highSlot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash word = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000001");
  auto micros = [](const timeval& time) {
    return int64_t(time.tv_sec) * 1000000 + time.tv_usec;
  };

  for (const bool occupied : {false, true}) {
    Storage storage;
    for (uint64_t i = 0; i < rows; ++i) {
      storage.emplace(StorageKeyView(other, Hash(uint256_t(i + 1000))),
        i % 2 == 0 ? word : Hash{});
    }
    storage.emplace(StorageKeyView(target, highSlot), occupied ? word : Hash{});
#if defined(BDK_EXECUTIONCONTEXT_OCCUPANCY_INDEX)
    auto occupancy = ExecutionContext::buildStorageOccupancy(storage);
#endif
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts code;
    auto builder = ExecutionContext::Builder()
      .accounts(accounts).storage(storage).contracts(contracts).evmContracts(code)
      .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{})
      .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0));
#if defined(BDK_EXECUTIONCONTEXT_OCCUPANCY_INDEX)
    builder.storageOccupancy(occupancy);
#endif
    ExecutionContext context = builder.build();
    size_t oracle = 0;
    for (const auto& [key, value] : storage) {
      if (key.first == target && value != Hash{}) ++oracle;
    }
    REQUIRE((oracle != 0) == occupied);
    for (unsigned repetition = 0; repetition < 3; ++repetition) {
      rusage before{}, after{};
      REQUIRE(getrusage(RUSAGE_SELF, &before) == 0);
      const auto wallBefore = std::chrono::steady_clock::now();
      uint64_t observed = 0;
      for (uint64_t attempt = 0; attempt < attempts; ++attempt) {
        observed += context.inspectCreationDestination(target).storageOccupied ? 1 : 0;
      }
      const auto wallAfter = std::chrono::steady_clock::now();
      REQUIRE(getrusage(RUSAGE_SELF, &after) == 0);
      CHECK(observed == (occupied ? attempts : 0));
      std::cout << "OCCUPANCY_METRIC occupied=" << occupied
                << " rows=" << rows + 1 << " attempts=" << attempts
                << " repetition=" << repetition
                << " wall_us=" << std::chrono::duration_cast<std::chrono::microseconds>(wallAfter - wallBefore).count()
                << " cpu_us=" << micros(after.ru_utime) + micros(after.ru_stime)
                                - micros(before.ru_utime) - micros(before.ru_stime)
                << " peak_rss_kb=" << after.ru_maxrss << '\n';
    }
#if defined(BDK_EXECUTIONCONTEXT_OCCUPANCY_INDEX)
    CHECK(context.debugCreationStorageRowsExamined() == 0);
#endif
  }
}
