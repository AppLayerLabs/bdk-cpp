#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/evmcontractexecutor.h"
#include "contract/executioncontext.h"
#include "bytes/hex.h"
#include "bytes/cast.h"
#include "evmone/evmone.h"
#include <array>
#include <functional>
#include <memory>
#include <set>

namespace TSStoreEdge {
Address address(uint8_t last) { Bytes data(20, 0); data[0] = 0xb7; data.back() = last; return Address(data); }
Hash word(uint64_t value) { return Hash(uint256_t(value)); }
evmc::bytes32 wire(uint64_t value) { return bytes::cast<evmc::bytes32>(word(value)); }
const Address target = address(1), sender = address(2);
const std::array<uint64_t,3> values{0,7,9};
// Independent literal original/current/new truth table; each row is N=0,7,9.
// Order: O=0(C=0,7,9), O=7(C=0,7,9), O=9(C=0,7,9).
const std::array<evmc_storage_status,27> truth{
  EVMC_STORAGE_ASSIGNED, EVMC_STORAGE_ADDED, EVMC_STORAGE_ADDED,
  EVMC_STORAGE_ADDED_DELETED, EVMC_STORAGE_ASSIGNED, EVMC_STORAGE_ASSIGNED,
  EVMC_STORAGE_ADDED_DELETED, EVMC_STORAGE_ASSIGNED, EVMC_STORAGE_ASSIGNED,
  EVMC_STORAGE_ASSIGNED, EVMC_STORAGE_DELETED_RESTORED, EVMC_STORAGE_DELETED_ADDED,
  EVMC_STORAGE_DELETED, EVMC_STORAGE_ASSIGNED, EVMC_STORAGE_MODIFIED,
  EVMC_STORAGE_MODIFIED_DELETED, EVMC_STORAGE_MODIFIED_RESTORED, EVMC_STORAGE_ASSIGNED,
  EVMC_STORAGE_ASSIGNED, EVMC_STORAGE_DELETED_ADDED, EVMC_STORAGE_DELETED_RESTORED,
  EVMC_STORAGE_MODIFIED_DELETED, EVMC_STORAGE_ASSIGNED, EVMC_STORAGE_MODIFIED_RESTORED,
  EVMC_STORAGE_DELETED, EVMC_STORAGE_MODIFIED, EVMC_STORAGE_ASSIGNED
};
const std::array<uint64_t,27> warmCost{
  100,20000,20000, 100,100,100, 100,100,100,
  100,100,100, 2900,100,2900, 100,100,100,
  100,100,100, 100,100,100, 2900,2900,100
};
// Test-only standard explicit-instantiation accessor; no class redefinition or
// production hook is needed to bound original-value metadata by touched keys.
struct Originals {
  using Member = ExecutionContext::OriginalStorage ExecutionContext::*;
  friend Member inspect(Originals);
};
template<class Tag, typename Tag::Member Pointer> struct Inspect {
  friend typename Tag::Member inspect(Tag) { return Pointer; }
};
template struct Inspect<Originals, &ExecutionContext::originalStorage_>;
struct Fixture {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context = ExecutionContext::Builder().storage(storage).storageOccupancy(occupancy)
    .accounts(accounts).contracts(contracts).evmContracts(code).blockGasLimit(1'000'000)
    .blockNumber(1).blockTimestamp(1).txIndex(0).blockCoinbase(Address{}).txOrigin(sender)
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
  EvmContractExecutor executor{AnyEncodedMessageHandler::from(*this),context,vm.get(),IndexingMode::RPC_TRACE};
  Fixture() { REQUIRE(vm); }
  Bytes onMessage(concepts::CallMessage auto& message) { return executor.execute(message); }
  Address onMessage(concepts::CreateMessage auto& message) { return executor.execute(message); }
  evmc_storage_status set(const Address& at, uint64_t slot, uint64_t value) {
    return executor.set_storage(bytes::cast<evmc::address>(at), wire(slot), wire(value));
  }
  void install(const Bytes& runtime) {
    auto account = context.createAccount(target); account.setNonce(1); account.setContractType(ContractType::EVM);
    const auto hash = Utils::sha3(runtime); account.setCode(context.checkEVMContract(hash,runtime),hash); context.commit();
  }
  void seed(uint64_t original, uint64_t current) {
    if (original != 0) context.store(target,word(0),word(original));
    context.commit();
    if (current != original) context.store(target,word(0),word(current));
  }
  size_t originalCount() const { return (context.*inspect(Originals{})).size(); }
};
}

TEST_CASE("Independent SSTORE truth table agrees with actual statuses and real warm engine gas",
          "[regression][sstore-edge]") {
  using namespace TSStoreEdge;
  for (size_t o=0;o<3;++o) for (size_t c=0;c<3;++c) for (size_t n=0;n<3;++n) {
    DYNAMIC_SECTION("original="<<values[o]<<" current="<<values[c]<<" new="<<values[n]) {
      const size_t index = o*9+c*3+n;
      Fixture direct; direct.seed(values[o],values[c]);
      const auto status = direct.set(target,0,values[n]);
      CHECK(status == truth[index]);
      CHECK(direct.context.retrieve(target,word(0)) == word(values[n]));
      Fixture engine;
      const Bytes runtime{0x60,uint8_t(values[n]),0x60,0x00,0x55,0x00};
      engine.install(runtime); engine.seed(values[o],values[c]);
      Gas gas(100'000); const Bytes input;
      EncodedCallMessage message(sender,target,gas,uint256_t(0),input);
      REQUIRE_NOTHROW(engine.executor.execute(message));
      CHECK(uint256_t(gas) == 100'000 - 6 - warmCost[index]);
      CHECK(engine.context.retrieve(target,word(0)) == word(values[n]));
    }
  }
  // Catch2 re-enters sections; the exhaustive table itself has every status.
  CHECK(std::set<int>(truth.begin(),truth.end()).size() == 9);
}

TEST_CASE("A third distinct nonzero SSTORE value stays dirty assigned",
          "[regression][sstore-edge]") {
  using namespace TSStoreEdge;
  Fixture env; env.seed(7,9);
  CHECK(env.set(target,0,17) == EVMC_STORAGE_ASSIGNED);
  CHECK(env.set(target,0,7) == EVMC_STORAGE_MODIFIED_RESTORED);
}

TEST_CASE("Seeded nested SSTORE frame corpus preserves originals across commits aborts and transactions",
          "[regression][sstore-edge]") {
  using namespace TSStoreEdge;
  constexpr size_t keys = 16;
  std::array<uint8_t,keys> canonical{}, current{};
  Fixture env;
  uint64_t random = 0x6d9f5a0c119b43e7ULL;
  const auto next = [&]() { random ^= random<<13; random ^= random>>7; random ^= random<<17; return random; };
  const auto at = [&](size_t key) { return address(uint8_t(10+key/4)); };
  const auto compare = [&] {
    for (size_t key=0;key<keys;++key) CHECK(env.context.retrieve(at(key),word(key%4)) == word(values[current[key]]));
    CHECK(env.originalCount() <= keys);
    for (const auto& [key,value] : env.context.*inspect(Originals{})) {
      bool found = false;
      for (size_t i=0;i<keys;++i) if (key.first == at(i) && key.second == word(i%4)) {
        CHECK(value == word(values[canonical[i]])); found = true;
      }
      CHECK(found);
    }
  };
  std::function<void(unsigned,unsigned)> frame;
  frame = [&](unsigned depth,unsigned actions) {
    for (unsigned i=0;i<actions;++i) {
      if (depth<4 && next()%5==0) {
        const auto before = current;
        auto checkpoint = env.context.checkpoint();
        frame(depth+1,4);
        if (next()&1) checkpoint.commit();
        else { checkpoint.revert(); current = before; }
      } else {
        const size_t key=next()%keys; const uint8_t value=uint8_t(next()%3);
        const auto expected = truth[size_t(canonical[key])*9+size_t(current[key])*3+value];
        CHECK(env.set(at(key),key%4,values[value]) == expected);
        current[key] = value;
      }
      compare();
    }
  };
  for (unsigned transaction=0;transaction<64;++transaction) {
    CAPTURE(transaction,random);
    frame(0,32);
    if (transaction%3==0) { env.context.revert(); current = canonical; }
    else { env.context.commit(); canonical = current; }
    CHECK(env.originalCount() == 0);
    compare();
  }
}

TEST_CASE("Repeated SSTORE no-ops do not grow persistent rows or per-key original metadata",
          "[regression][sstore-edge]") {
  using namespace TSStoreEdge;
  Fixture env;
  for (size_t i=0;i<10'000;++i) REQUIRE(env.set(target,0,0) == EVMC_STORAGE_ASSIGNED);
  CHECK(env.storage.empty()); CHECK(env.occupancy.nonzero.empty()); CHECK(env.originalCount() == 1);
  for (uint64_t slot=1;slot<=512;++slot) REQUIRE(env.set(target,slot,0) == EVMC_STORAGE_ASSIGNED);
  CHECK(env.storage.empty()); CHECK(env.occupancy.nonzero.empty()); CHECK(env.originalCount() == 513);
  env.context.commit(); CHECK(env.originalCount() == 0); CHECK(env.storage.empty());
}

TEST_CASE("SSTORE fresh-add clean-modify and unchanged gas boundaries cannot be interchanged",
          "[regression][sstore-edge]") {
  using namespace TSStoreEdge;
  struct Boundary {uint64_t original,next,low,high,left;};
  for (const auto& boundary : {Boundary{0,7,20'005,20'006,0}, Boundary{7,9,2'905,2'906,0}, Boundary{7,7,2'306,2'307,2'201}})
    for (bool enough : {false,true}) {
      DYNAMIC_SECTION("original="<<boundary.original<<" new="<<boundary.next<<" enough="<<enough) {
        Fixture env; env.install(Bytes{0x60,uint8_t(boundary.next),0x60,0x00,0x55,0x00});
        env.seed(boundary.original,boundary.original);
        Gas gas(enough ? boundary.high : boundary.low); const Bytes input;
        EncodedCallMessage message(sender,target,gas,uint256_t(0),input);
        if (enough) { CHECK_NOTHROW(env.executor.execute(message)); CHECK(uint256_t(gas) == boundary.left); }
        else { CHECK_THROWS_AS(env.executor.execute(message),OutOfGas); CHECK(uint256_t(gas) == 0); }
        CHECK(env.context.retrieve(target,word(0)) == word(enough ? boundary.next : boundary.original));
      }
    }
}

TEST_CASE("Every nonthrowing SSTORE allocation seam preserves storage and latches fatal execution failure",
          "[regression][sstore-edge]") {
  using namespace TSStoreEdge;
  using Point = ExecutionContext::StorageFaultPoint;
  for (auto point : {Point::OriginalMap,Point::JournalPush,Point::MapAssign,Point::IndexInsert})
    for (bool realEngine : {false,true}) {
      DYNAMIC_SECTION("point="<<int(point)<<" engine="<<realEngine) {
        Fixture env;
        if (realEngine) env.install(Bytes{0x60,0x07,0x60,0x00,0x55,0x00});
        env.context.armStorageFault(point);
        if (realEngine) {
          Gas gas(100'000); const Bytes input;
          EncodedCallMessage message(sender,target,gas,uint256_t(0),input);
          CHECK_THROWS_AS(env.executor.execute(message),DynamicException);
        } else CHECK(env.set(target,0,7) == EVMC_STORAGE_ASSIGNED);
        CHECK(env.context.hasStorageFault());
        CHECK(env.context.retrieve(target,word(0)) == Hash{});
        CHECK(env.storage.empty());
        env.context.revert();
        CHECK_FALSE(env.context.hasStorageFault()); CHECK(env.originalCount() == 0);
        CHECK(env.occupancy.nonzero.empty()); CHECK(env.storage.empty());
      }
    }
}
