#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/encodedmessages.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "../sdktestsuite.hpp"
#include "safemap-variant.h"
#include <atomic>
#include <map>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

// Every reused alias refers to one existing scalar bucket, with no intervening
// insertion, erasure, rehash, owner destruction, or nested-object replacement.
namespace PersistentAliases {
using Map = AliasVariant::SafeUnorderedMap<uint64_t,uint64_t>;
using Raw = boost::unordered_flat_map<uint64_t,uint64_t,SafeHash>;
uint64_t value(const Map& map) { return map.at(1); }
const uint64_t* address(const Map& map) { return &map.at(1); }
uint64_t& acquire(Map& map,int mode) {
  if(mode==0) return map.at(1);
  if(mode==1) {uint64_t key=1;return map[key];}
  return map[uint64_t(1)];
}

class CountedMap final : public Map {
  using Base = PersistentAliases::Map;
public:
  using Base::Base;
  size_t commits=0,reverts=0;
  void revert() override {++reverts;Base::revert();}
  void resetCounts() {commits=0;reverts=0;}

private:
  void applyCommit() noexcept override {
    ++commits;
    Base::applyCommit();
  }
};

struct NestedValue {
  std::vector<uint64_t> values{3, 5};
  static inline size_t assignments = 0;

  NestedValue() = default;
  NestedValue(const NestedValue&) = default;
  NestedValue& operator=(const NestedValue& other) {
    ++assignments;
    values = other.values;
    return *this;
  }
  bool operator==(const NestedValue&) const = default;
};

struct CopyTracked {
  uint64_t value = 0;
  static inline size_t copies = 0;
  static inline bool throwNextCopy = false;
  CopyTracked() = default;
  explicit CopyTracked(uint64_t initial) : value(initial) {}
  CopyTracked(const CopyTracked& other) : value(other.value) {
    if (std::exchange(throwNextCopy, false)) throw std::runtime_error("Injected map value copy failure");
    ++copies;
  }
  CopyTracked(CopyTracked&&) = default;
  CopyTracked& operator=(const CopyTracked&) = default;
  CopyTracked& operator=(CopyTracked&&) = default;
};
struct MoveThrowTracked {
  uint64_t value = 0;
  static inline size_t copies = 0;
  static inline bool throwNextMove = false;
  MoveThrowTracked() = default;
  explicit MoveThrowTracked(uint64_t initial) : value(initial) {}
  MoveThrowTracked(const MoveThrowTracked& other) : value(other.value) { ++copies; }
  MoveThrowTracked(MoveThrowTracked&& other) : value(other.value) {
    if (std::exchange(throwNextMove, false))
      throw std::runtime_error("Injected map node value move failure");
  }
  MoveThrowTracked& operator=(const MoveThrowTracked&) = default;
  MoveThrowTracked& operator=(MoveThrowTracked&&) = default;
};
using TrackedRaw = boost::unordered_flat_map<uint64_t, CopyTracked, SafeHash>;
using MoveThrowRaw = boost::unordered_flat_map<uint64_t, MoveThrowTracked, SafeHash>;
TrackedRaw makeTrackedRaw() {
  TrackedRaw values;
  for (uint64_t key = 0; key < 256; ++key) values.try_emplace(key, key);
  return values;
}
} // namespace PersistentAliases

// The tracked fixture's equality covers its entire stored vector. Its static
// assignment counter observes the same conditional restore as the native maps.
template <> inline constexpr bool
  SafeUnorderedMapDetail::hasExactComparison<PersistentAliases::NestedValue> = true;

namespace PersistentAliases {
class AliasProbe final : public DynamicContract {
public:
  CountedMap values;
  SafeUnorderedMap<uint64_t, NestedValue> nested{this, {{1, NestedValue{}}}};
  SafeUnorderedMap<uint64_t, CopyTracked> ordinaryOnly{this, makeTrackedRaw()};
  SafeUnorderedMap<uint64_t, CopyTracked> initiallyEmpty{this};
  SafeUnorderedMap<uint64_t, MoveThrowTracked> nodeInserted{this};
  MoveThrowTracked* nodeAlias = nullptr;
  uint64_t* cached=nullptr; // Deliberately transient test cache; never serialized.
  bool entered=false;
  uint64_t afterFailedChild=0;
  bool caughtEvmRevert=false;
  AliasProbe(const Address& self,const Address& creator,uint64_t chain,uint64_t initial=7)
    : DynamicContract("PersistentAliasProbe",self,creator,chain),values(this,Raw{{1,initial}}) { initialize(); }
  AliasProbe(const Address& self,const DB& db)
    : DynamicContract(self,db),values(this,Raw{{1,UintConv::bytesToUint64(
        db.get(std::string("scalar"),getNewPrefix("alias_")))}}) { initialize(); }
  uint64_t current() const {return std::as_const(values).at(1);}
  const uint64_t* currentAddress() const {return &std::as_const(values).at(1);}
  DBBatch dump() const override {
    DBBatch batch=BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("scalar"),UintConv::uint64ToBytes(current()),getNewPrefix("alias_"));
    return batch;
  }
  uint64_t dumpedScalar() const {
    Bytes key=getNewPrefix("alias_");Utils::appendBytes(key,StrConv::stringToBytes("scalar"));
    const auto batch=dump();
    for(const auto& row:batch.getPuts()) if(row.key==key) return UintConv::bytesToUint64(row.value);
    throw DynamicException("Alias diagnostic dump missing scalar");
  }
  void act(const uint64_t& operation) {
    entered=true;
    if(operation==0) {cached=&values.at(1);return;}
    if (operation == 20) {
      try {
        callContractFunction(getContractAddress(), &AliasProbe::act, uint64_t(21));
      } catch (const std::exception&) {
        // Native failure poisons the root, but the callback body can still
        // touch a valid alias before the host rejects the root outcome.
      }
      if (cached == nullptr || cached != currentAddress() || current() != 7)
        throw DynamicException("Alias diagnostic child did not restore its value");
      *cached = 11;
      return;
    }
    if (operation == 21) {
      cached = &values.at(1);
      *cached = 9;
      throw DynamicException("Alias diagnostic controlled child failure");
    }
    if (operation == 22) {
      callContractFunction(getContractAddress(), &AliasProbe::act, uint64_t(23));
      return;
    }
    if (operation == 23) {
      cached = &values.at(1);
      *cached = 13;
      return;
    }
    if (operation == 26) {
      // Enroll by ordinary mutation before the child first exposes an alias.
      values.insert_or_assign(uint64_t(1), uint64_t(7));
      try {
        callContractFunction(getContractAddress(), &AliasProbe::act, uint64_t(27));
      } catch (const std::exception&) {
        // The failing child is allowed to return to this callback body.
      }
      afterFailedChild = current();
      return;
    }
    if (operation == 27) {
      values.at(1) = 9;
      throw DynamicException("Alias diagnostic pre-enrolled child failure");
    }
    if (operation == 28) {
      values.insert_or_assign(uint64_t(1), uint64_t(8));
      const Address relayTarget{bytes::hex("0x3000000000000000000000000000000000000004")};
      try {
        payTo(relayTarget, uint256_t(0));
      } catch (const std::exception&) {
        caughtEvmRevert = true;
      }
      afterFailedChild = current();
      return;
    }
    if (operation == 29) {
      values.at(1) = 9;
      return;
    }
    if (operation == 30 || operation == 32) {
      Map replacement(Raw{{1, 8}});
      static_cast<Map&>(values) = replacement;
      if (operation == 30) {
        try {
          callContractFunction(getContractAddress(), &AliasProbe::act, uint64_t(31));
        } catch (const std::exception&) {
          // Observe the failed child's restoration before root abort.
        }
        afterFailedChild = current();
      } else {
        callContractFunction(getContractAddress(), &AliasProbe::act, uint64_t(33));
      }
      return;
    }
    if (operation == 31 || operation == 33) {
      values.at(1) = 9;
      if (operation == 31) throw DynamicException("Alias diagnostic assigned-map child failure");
      return;
    }
    if (operation == 34 || operation == 35) {
      // This registers an owned map without exposing a mutable alias.
      ordinaryOnly.erase(uint64_t(999999));
      if (operation == 35) throw DynamicException("Ordinary-only map root abort");
      return;
    }
    if (operation == 36) {
      // Assignment replaces the entire map and invalidates its old aliases.
      SafeUnorderedMap<uint64_t, CopyTracked> replacement(makeTrackedRaw());
      ordinaryOnly = replacement;
      return;
    }
    if (operation == 37) {
      // The existing-key journal must copy its value before an alias escapes.
      CopyTracked::throwNextCopy = true;
      (void)ordinaryOnly[uint64_t(0)];
      return;
    }
    if (operation == 38) {
      // begin() yields end() here; no element or mutable alias can escape.
      if (initiallyEmpty.begin() != initiallyEmpty.end())
        throw DynamicException("Empty begin unexpectedly returned an element");
      return;
    }
    if (operation == 39) {
      // Populate only through ordinary insertion after the empty begin root.
      for (uint64_t key = 0; key < 256; ++key)
        initiallyEmpty.insert_or_assign(key, CopyTracked{key});
      return;
    }
    if (operation == 40) {
      auto it = initiallyEmpty.begin();
      if (it == initiallyEmpty.end() || it->first != 1)
        throw DynamicException("Nonempty begin control lost its sole element");
      it->second.value = 9;
      throw DynamicException("Nonempty begin control root abort");
    }
    if (operation == 41) {
      initiallyEmpty.insert_or_assign(uint64_t(1), CopyTracked{7});
      return;
    }
    if (operation == 42) {
      MoveThrowRaw::init_type item{uint64_t(1), MoveThrowTracked{7}};
      MoveThrowTracked::throwNextMove = true;
      (void)nodeInserted.insert(std::move(item));
      return;
    }
    if (operation == 43) {
      for (uint64_t key = 0; key < 256; ++key)
        nodeInserted.insert_or_assign(key, MoveThrowTracked{key});
      return;
    }
    if (operation == 44) {
      MoveThrowRaw::init_type item{uint64_t(1), MoveThrowTracked{7}};
      auto [it, inserted] = nodeInserted.insert(std::move(item));
      if (!inserted) throw DynamicException("Node iterator control did not insert");
      nodeAlias = &it->second;
      return;
    }
    if (operation == 45) {
      if (nodeAlias == nullptr) throw DynamicException("Node iterator control lost its alias");
      nodeAlias->value = 9;
      throw DynamicException("Node iterator control root abort");
    }
    if (operation == 10) {
      (void)nested.at(1);
      return;
    }
    if (operation == 12) {
      callContractFunction(getContractAddress(), &AliasProbe::act, uint64_t(11));
      return;
    }
    if (operation == 13 || operation == 14) {
      Map replacement(Raw{{2, 23}});
      replacement.at(2) = 29;
      static_cast<Map&>(values) = replacement;
      if (operation == 14) throw DynamicException("Alias diagnostic controlled failure");
      return;
    }
    if(operation==4 || operation==5 || operation==7 || operation==9) {
      uint64_t& fresh=values.at(1);
      if(operation==5) cached=&fresh;
      fresh=operation==5?8:operation==7?13:operation==9?17:9;
      if(operation==4 || operation==5) throw DynamicException("Alias diagnostic controlled failure");
      return;
    }
    // This const read neither enrolls the map nor creates an undo entry.
    if(cached==nullptr || cached!=currentAddress()) throw DynamicException("Alias diagnostic invalid cache precondition");
    if (operation == 11) {
      *cached = 19;
      throw DynamicException("Alias diagnostic controlled failure");
    }
    if(operation==3 || operation==8) (void)values.end();
    *cached=operation==6?11:9;
    if(operation==1 || operation==3 || operation==6) throw DynamicException("Alias diagnostic controlled failure");
  }
private:
  void initialize() {
    values.commit();values.enableRegister();values.resetCounts();registerContractFunctions();
    nested.enableRegister();
    ordinaryOnly.enableRegister();
    initiallyEmpty.enableRegister();
    nodeInserted.enableRegister();
  }
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("act",&AliasProbe::act,FunctionTypes::NonPayable,this));
  }
};

struct Harness {
  static inline std::atomic<size_t> sequence=0;
  const std::string root=SDKTestSuite::createTestDumpPath("persistentAliasHost"+std::to_string(sequence++));
  const Options options=SDKTestSuite::getOptionsForTest(root,false,"",26656,26657,0,1,{},0,1000,"1s","0s",8545);
  Blockchain chain{options,"persistent-alias-diagnostic"}; // Never started.
  std::unique_ptr<evmc_vm,decltype(&evmc_destroy)> vm{evmc_create_evmone(),evmc_destroy};
  const Address sender{bytes::hex("0x1000000000000000000000000000000000000001")};
  const Address target{bytes::hex("0x2000000000000000000000000000000000000002")};
  const Address relay{bytes::hex("0x3000000000000000000000000000000000000004")};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  AliasProbe* probe=nullptr;
  Harness() {
    REQUIRE(vm!=nullptr);
    accounts.emplace(sender,NonNullUniquePtr<Account>(uint256_t("1000000000000000000"),uint64_t(0)));
    auto account=NonNullUniquePtr<Account>(uint256_t(0),uint64_t(1));account->contractType=ContractType::CPP;
    accounts.emplace(target,std::move(account));
    auto owner=std::make_unique<AliasProbe>(target,sender,options.getChainID());probe=owner.get();
    contracts.emplace(target,std::move(owner));
  }
  void installRevertingRelay() {
    Bytes calldata=Utils::makeBytes(Utils::sha3(StrConv::stringToBytes("act(uint64)")));
    calldata.resize(4);
    Utils::appendBytes(calldata,ABI::Encoder::encodeData(uint64_t(29)));
    REQUIRE(calldata.size()<256);
    Bytes code{0x60,uint8_t(calldata.size()),0x60,0,0x5f,0x39,
      0x5f,0x5f,0x60,uint8_t(calldata.size()),0x5f,0x5f,0x73};
    Utils::appendBytes(code,target);
    Utils::appendBytes(code,Bytes{0x5a,0xf1,0x50,0x5f,0x5f,0xfd});
    REQUIRE(code.size()<256);
    code[3]=uint8_t(code.size());
    Utils::appendBytes(code,calldata);
    auto shared=std::make_shared<Bytes>(code);
    auto account=NonNullUniquePtr<Account>(uint256_t(0),uint64_t(1));
    account->contractType=ContractType::EVM;
    account->codeHash=Utils::sha3(*shared);
    account->code=shared;
    accounts.emplace(relay,std::move(account));
    evmContracts.emplace(Utils::sha3(*shared),std::move(shared));
  }
  void installNoopRelay() {
    auto shared=std::make_shared<Bytes>(Bytes{0x00}); // STOP, with no native callback.
    auto account=NonNullUniquePtr<Account>(uint256_t(0),uint64_t(1));
    account->contractType=ContractType::EVM;
    account->codeHash=Utils::sha3(*shared);
    account->code=shared;
    accounts.emplace(relay,std::move(account));
    evmContracts.emplace(Utils::sha3(*shared),std::move(shared));
  }
  bool invokeUnrelatedEvm() {
    probe->entered=false;
    auto context=ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts)
      .evmContracts(evmContracts).blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1)
      .txIndex(0).blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    bool threw=false;
    {
      ContractHost host(vm.get(),chain.storage(),Hash{},context);
      Gas gas(1'000'000);
      const Bytes emptyInput;
      EncodedCallMessage message(sender,relay,gas,uint256_t(0),emptyInput);
      try {(void)host.execute(message);} catch(const std::exception&) {threw=true;}
    }
    REQUIRE_FALSE(probe->entered);
    REQUIRE(probe->getHost()==nullptr);
    return threw;
  }
  bool invoke(uint64_t operation,bool simulation=false) {
    probe->entered=false;
    auto context=ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(sender).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    Bytes data=Utils::makeBytes(Utils::sha3(StrConv::stringToBytes("act(uint64)")));data.resize(4);
    Utils::appendBytes(data,ABI::Encoder::encodeData(operation));
    bool threw=false;
    {
      ContractHost host(vm.get(),chain.storage(),Hash{},context);
      Gas gas(1'000'000);EncodedCallMessage message(sender,target,gas,uint256_t(0),data);
      try {if(simulation) (void)host.simulate(message);else (void)host.execute(message);}
      catch(const std::exception&) {threw=true;}
    } // Actual host destruction/finalization before any observation below.
    REQUIRE(probe->entered);
    REQUIRE(probe->getHost()==nullptr);
    return threw;
  }
  bool invokeThroughEvm(uint64_t operation) {
    Bytes calldata=Utils::makeBytes(Utils::sha3(StrConv::stringToBytes("act(uint64)")));
    calldata.resize(4);
    Utils::appendBytes(calldata,ABI::Encoder::encodeData(operation));
    REQUIRE(calldata.size()<256);
    Bytes code{0x60,uint8_t(calldata.size()),0x60,0,0x5f,0x39,
      0x5f,0x5f,0x60,uint8_t(calldata.size()),0x5f,0x5f,0x73};
    Utils::appendBytes(code,target);
    Utils::appendBytes(code,Bytes{0x5a,0xf1,0x50,0x60,0x2a,0x60,0x01,0x55,0x5f,0x5f,0xf3});
    REQUIRE(code.size()<256);
    code[3]=uint8_t(code.size());
    Utils::appendBytes(code,calldata);
    auto shared=std::make_shared<Bytes>(code);
    auto account=NonNullUniquePtr<Account>(uint256_t(0),uint64_t(1));
    account->contractType=ContractType::EVM;
    account->codeHash=Utils::sha3(*shared);
    account->code=shared;
    accounts.emplace(relay,std::move(account));
    evmContracts.emplace(Utils::sha3(*shared),std::move(shared));

    auto context=ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts)
      .evmContracts(evmContracts).blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1)
      .txIndex(0).blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    bool threw=false;
    {
      ContractHost host(vm.get(),chain.storage(),Hash{},context);
      Gas gas(1'000'000);
      const Bytes emptyInput;
      EncodedCallMessage message(sender,relay,gas,uint256_t(0),emptyInput);
      try {(void)host.execute(message);} catch(const std::exception&) {threw=true;}
    }
    REQUIRE(probe->entered);
    REQUIRE(probe->getHost()==nullptr);
    return threw;
  }
  void requireValidCache() const {
    REQUIRE(probe->cached!=nullptr);REQUIRE(probe->cached==probe->currentAddress());
  }
};
}

TEST_CASE("Valid scalar references across commit retain rollback safety",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  const int mode=GENERATE(0,1,2);
  DYNAMIC_SECTION("Acquisition="<<mode<<" variant="<<AliasVariant::name) {
    Map map(Raw{{1,7}});uint64_t* alias=&acquire(map,mode);
    map.commit();REQUIRE(alias==address(map));REQUIRE(value(map)==7);
    *alias=9;map.revert();
    INFO("Post-commit alias observed="<<value(map));CHECK(value(map)==7);
  }
}

TEST_CASE("Valid singleton iterators across commit retain rollback safety",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  const int mode=GENERATE(0,1,2,3);
  DYNAMIC_SECTION("Acquisition="<<mode<<" variant="<<AliasVariant::name) {
    Map map(mode==3?Raw{}:Raw{{1,7}});
    auto iterator=[&] {
      if(mode==0) return map.find(1);
      if(mode==1) return map.begin();
      Raw::init_type item{1,7};return map.insert(std::move(item)).first;
    }();
    uint64_t* alias=&iterator->second;map.commit();
    REQUIRE(map.size()==1);REQUIRE(alias==address(map));REQUIRE(value(map)==7);
    iterator->second=9;map.revert();
    INFO("Post-commit iterator observed="<<value(map));CHECK(value(map)==7);
  }
}

TEST_CASE("Explicit commit advances the baseline for a retained scalar reference",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  Map map(Raw{{1, 7}});
  uint64_t* alias = &map.at(1);
  map.commit();
  REQUIRE(alias == address(map));

  *alias = 17;
  map.commit();
  REQUIRE(alias == address(map));
  REQUIRE(value(map) == 17);

  *alias = 23;
  map.revert();
  REQUIRE(value(map) == 17);
  REQUIRE(alias == address(map));

  *alias = 29;
  map.revert();
  CHECK(value(map) == 17);
}

TEST_CASE("Valid existing scalar aliases across nonstructural revert remain safe",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  const bool iterator=GENERATE(false,true);
  DYNAMIC_SECTION("Iterator="<<iterator<<" variant="<<AliasVariant::name) {
    Map map(Raw{{1,7}});uint64_t* alias=iterator?&map.begin()->second:&map.at(1);
    *alias=9;map.revert();REQUIRE(value(map)==7);REQUIRE(alias==address(map));
    *alias=11;map.revert();
    INFO("Second nonstructural revert observed="<<value(map));CHECK(value(map)==7);
  }
}

TEST_CASE("Reacquired at and subscript match a 32-cycle transaction model",
          "[regression][persistent-alias-positive]") {
  using namespace PersistentAliases;
  const int mode=GENERATE(0,1,2);
  DYNAMIC_SECTION("Acquisition="<<mode<<" variant="<<AliasVariant::name) {
    Map map(Raw{{1,7}});std::map<uint64_t,uint64_t> model{{1,7}};
    for(uint64_t cycle=0;cycle<32;++cycle) {
      acquire(map,mode)=100+cycle;
      if(cycle%3==0) {map.commit();model.at(1)=100+cycle;}else map.revert();
      REQUIRE(value(map)==model.at(1));
    }
  }
}

TEST_CASE("Real later host alias writes enroll and journal for failure or simulation",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  const bool simulation=GENERATE(false,true);
  DYNAMIC_SECTION("Simulation="<<simulation<<" variant="<<AliasVariant::name) {
    Harness fixture;REQUIRE_FALSE(fixture.invoke(0));fixture.requireValidCache();
    REQUIRE(fixture.probe->values.commits==1);fixture.probe->values.resetCounts();
    REQUIRE(fixture.invoke(simulation?2:1,simulation)==!simulation);
    fixture.requireValidCache();
    // Mechanism control: no wrapper call means the second host never enrolls.
    INFO("Observed later-host finalizer count="<<fixture.probe->values.reverts);
    INFO("Missing enrollment observed="<<fixture.probe->current());
    CHECK(fixture.probe->current()==7);CHECK(fixture.probe->dumpedScalar()==7);
  }
}

TEST_CASE("End enrollment alone protects the old alias with an undo journal",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  const bool simulation=GENERATE(false,true);
  DYNAMIC_SECTION("Simulation="<<simulation<<" variant="<<AliasVariant::name) {
    Harness fixture;REQUIRE_FALSE(fixture.invoke(0));fixture.requireValidCache();
    fixture.probe->values.resetCounts();
    REQUIRE(fixture.invoke(simulation?8:3,simulation)==!simulation);
    fixture.requireValidCache();
    // The real finalizer ran exactly once; the independent defect is empty undo.
    REQUIRE(fixture.probe->values.reverts==1);
    INFO("Enrolled but missing journal observed="<<fixture.probe->current());
    CHECK(fixture.probe->current()==7);CHECK(fixture.probe->dumpedScalar()==7);
  }
}

TEST_CASE("Rollback then alias-only later failure preserves the boundary value",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  Harness fixture;REQUIRE(fixture.invoke(5));
  REQUIRE(fixture.probe->current()==7);fixture.requireValidCache();
  REQUIRE(fixture.probe->values.reverts==1);fixture.probe->values.resetCounts();
  REQUIRE(fixture.invoke(1));fixture.requireValidCache();
  INFO("Observed later-host finalizer count="<<fixture.probe->values.reverts);
  CHECK(fixture.probe->current()==7);CHECK(fixture.probe->dumpedScalar()==7);
}

TEST_CASE("Three hosts preserve alias-only successful value on later failure",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  Harness fixture;REQUIRE_FALSE(fixture.invoke(0));fixture.requireValidCache();
  REQUIRE_FALSE(fixture.invoke(2));REQUIRE(fixture.probe->current()==9);fixture.requireValidCache();
  fixture.probe->values.resetCounts();REQUIRE(fixture.invoke(6));fixture.requireValidCache();
  INFO("Observed third-host finalizer count="<<fixture.probe->values.reverts);
  CHECK(fixture.probe->current()==9);CHECK(fixture.probe->dumpedScalar()==9);
}

TEST_CASE("Rollback then alias-only later simulation discards its write",
          "[regression][persistent-alias-diagnostic]") {
  using namespace PersistentAliases;
  Harness fixture;REQUIRE(fixture.invoke(5));
  REQUIRE(fixture.probe->current()==7);fixture.requireValidCache();
  REQUIRE(fixture.probe->values.reverts==1);fixture.probe->values.resetCounts();
  REQUIRE_FALSE(fixture.invoke(2,true));fixture.requireValidCache();
  INFO("Post-rollback simulation finalizer count="<<fixture.probe->values.reverts);
  CHECK(fixture.probe->current()==7);CHECK(fixture.probe->dumpedScalar()==7);
}

TEST_CASE("A first alias in a failed nested frame remains undoable at root abort",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness fixture;
  REQUIRE(fixture.probe->current() == 7);
  REQUIRE(fixture.invoke(20));
  REQUIRE(fixture.probe->cached == fixture.probe->currentAddress());
  CHECK(fixture.probe->current() == 7);
  CHECK(fixture.probe->dumpedScalar() == 7);

  Harness committed;
  REQUIRE_FALSE(committed.invoke(22));
  CHECK(committed.probe->current() == 13);
  CHECK(committed.probe->dumpedScalar() == 13);
}

TEST_CASE("Caught native failure under an EVM root restores map and EVM state",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness failed;
  REQUIRE(failed.invokeThroughEvm(20));
  CHECK(failed.probe->current() == 7);
  CHECK(failed.probe->dumpedScalar() == 7);
  CHECK(failed.slots.empty());

  Harness committed;
  REQUIRE_FALSE(committed.invokeThroughEvm(22));
  CHECK(committed.probe->current() == 13);
  CHECK(committed.probe->dumpedScalar() == 13);
  CHECK(committed.slots.size() == 1);
}

TEST_CASE("A pre-enrolled map restores its first alias after child failure",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness fixture;
  REQUIRE(fixture.invoke(26));
  CHECK(fixture.probe->afterFailedChild == 7);
  CHECK(fixture.probe->current() == 7);
  CHECK(fixture.probe->dumpedScalar() == 7);
}

TEST_CASE("A caught EVM revert restores a pre-enrolled map before root abort",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness fixture;
  fixture.installRevertingRelay();
  const bool rootAborted = fixture.invoke(28);
  REQUIRE(fixture.probe->caughtEvmRevert);
  CHECK(fixture.probe->afterFailedChild == 8);
  CHECK(rootAborted);
  CHECK(fixture.probe->current() == 7);
  CHECK(fixture.probe->dumpedScalar() == 7);
}

TEST_CASE("An assigned parent map restores a failed first alias and commits a successful child",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness failed;
  REQUIRE(failed.invoke(30));
  CHECK(failed.probe->afterFailedChild == 8);
  CHECK(failed.probe->current() == 7);
  CHECK(failed.probe->dumpedScalar() == 7);

  Harness committed;
  REQUIRE_FALSE(committed.invoke(32));
  CHECK(committed.probe->current() == 9);
  CHECK(committed.probe->dumpedScalar() == 9);
}

TEST_CASE("Ordinary-only owned map use does not copy dormant state in later unrelated calls",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness fixture;
  REQUIRE(fixture.probe->ordinaryOnly.size() == 256);
  REQUIRE_FALSE(fixture.invoke(34));
  CHECK_FALSE(SafeAliasRegistry::contains(fixture.probe->ordinaryOnly));

  auto context = ExecutionContext::Builder().storage(fixture.slots).accounts(fixture.accounts)
    .contracts(fixture.contracts).evmContracts(fixture.evmContracts)
    .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(fixture.sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(fixture.options.getChainID())).txGasPrice(uint256_t(0)).build();
  CopyTracked::copies = 0;
  for (size_t depth = 0; depth < 4; ++depth) {
    const auto snapshots = SafeAliasRegistry::snapshot(context, SafeAliasRegistry::Boundary::Frame);
    INFO("dormant map copies after frame depth " << depth + 1 << ": " << CopyTracked::copies);
    CHECK(CopyTracked::copies == 0);
  }

  fixture.installNoopRelay();
  CopyTracked::copies = 0;
  REQUIRE_FALSE(fixture.invokeUnrelatedEvm());
  INFO("dormant map copies in unrelated EVM root: " << CopyTracked::copies);
  CHECK(CopyTracked::copies == 0);

  Harness aborted;
  REQUIRE(aborted.invoke(35));
  CHECK_FALSE(SafeAliasRegistry::contains(aborted.probe->ordinaryOnly));
  aborted.installNoopRelay();
  CopyTracked::copies = 0;
  REQUIRE_FALSE(aborted.invokeUnrelatedEvm());
  INFO("dormant map copies after an aborted root: " << CopyTracked::copies);
  CHECK(CopyTracked::copies == 0);

  Harness assigned;
  REQUIRE_FALSE(assigned.invoke(36));
  CHECK_FALSE(SafeAliasRegistry::contains(assigned.probe->ordinaryOnly));
  assigned.installNoopRelay();
  CopyTracked::copies = 0;
  REQUIRE_FALSE(assigned.invokeUnrelatedEvm());
  INFO("dormant map copies after assignment: " << CopyTracked::copies);
  CHECK(CopyTracked::copies == 0);
}

TEST_CASE("A throwing map alias accessor does not persist without a returned alias",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness fixture;
  REQUIRE(fixture.probe->ordinaryOnly.size() == 256);
  REQUIRE(fixture.invoke(37));
  REQUIRE_FALSE(CopyTracked::throwNextCopy);
  CHECK_FALSE(SafeAliasRegistry::contains(fixture.probe->ordinaryOnly));
  fixture.installNoopRelay();
  CopyTracked::copies = 0;
  REQUIRE_FALSE(fixture.invokeUnrelatedEvm());
  INFO("dormant copies after throwing accessor: " << CopyTracked::copies);
  CHECK(CopyTracked::copies == 0);
}

TEST_CASE("Empty mutable begin does not retain a dormant owned map after ordinary population",
          "[regression][empty-map-begin]") {
  using namespace PersistentAliases;
  Harness fixture;
  REQUIRE(fixture.probe->initiallyEmpty.empty());
  REQUIRE_FALSE(fixture.invoke(38));
  CHECK_FALSE(SafeAliasRegistry::contains(fixture.probe->initiallyEmpty));
  REQUIRE_FALSE(fixture.invoke(39));
  REQUIRE(fixture.probe->initiallyEmpty.size() == 256);
  CHECK_FALSE(SafeAliasRegistry::contains(fixture.probe->initiallyEmpty));
  fixture.installNoopRelay();
  CopyTracked::copies = 0;
  REQUIRE_FALSE(fixture.invokeUnrelatedEvm());
  INFO("dormant copies after empty begin and ordinary population: " << CopyTracked::copies);
  CHECK(CopyTracked::copies == 0);

  Harness control;
  REQUIRE_FALSE(control.invoke(41));
  REQUIRE(control.invoke(40));
  CHECK(std::as_const(control.probe->initiallyEmpty).at(1).value == 7);
}

TEST_CASE("A throwing node insertion does not persist an unreturned mutable iterator",
          "[regression][native-map-node-insert]") {
  using namespace PersistentAliases;
  Harness fixture;
  REQUIRE(fixture.probe->nodeInserted.empty());
  REQUIRE(fixture.invoke(42));
  REQUIRE_FALSE(MoveThrowTracked::throwNextMove);
  CHECK(fixture.probe->nodeInserted.empty());
  CHECK_FALSE(SafeAliasRegistry::contains(fixture.probe->nodeInserted));
  REQUIRE_FALSE(fixture.invoke(43));
  REQUIRE(fixture.probe->nodeInserted.size() == 256);
  CHECK_FALSE(SafeAliasRegistry::contains(fixture.probe->nodeInserted));
  fixture.installNoopRelay();
  MoveThrowTracked::copies = 0;
  REQUIRE_FALSE(fixture.invokeUnrelatedEvm());
  INFO("dormant node-map copies in unrelated root: " << MoveThrowTracked::copies);
  CHECK(MoveThrowTracked::copies == 0);

  Harness control;
  REQUIRE_FALSE(control.invoke(44));
  REQUIRE(control.probe->nodeAlias != nullptr);
  REQUIRE(control.invoke(45));
  CHECK(std::as_const(control.probe->nodeInserted).at(1).value == 7);
}

TEST_CASE("A failed frame retires a provisional map owner before root finalization",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness fixture;
  auto context = ExecutionContext::Builder().storage(fixture.slots).accounts(fixture.accounts)
    .contracts(fixture.contracts).evmContracts(fixture.evmContracts)
    .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(fixture.sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(fixture.options.getChainID())).txGasPrice(uint256_t(0)).build();
  ContractStack stack;
  size_t depth = 0;
  const Address provisional{bytes::hex("0x3000000000000000000000000000000000000003")};
  {
    auto checkpoint = context.checkpoint();
    {
      MessageDispatcher::ContractStackFrame frame(stack, context, depth);
      auto owner = std::make_unique<AliasProbe>(provisional, fixture.sender, fixture.options.getChainID());
      auto* map = &owner->values;
      auto* identity = owner.get();
      context.addContract(provisional, std::move(owner));
      SafeAliasRegistry::remember(*map, identity,
        [](SafeBase&, SafeAliasRegistry::Boundary) -> SafeAliasRegistry::Action { return [] {}; });
      stack.registerVariableUse(*map);
      REQUIRE(SafeAliasRegistry::contains(*map));
    }
    // The stack frame has restored its map while the owner is still alive.
    REQUIRE(stack.getUsedVars().size() == 1);
  }
  REQUIRE_FALSE(fixture.contracts.contains(provisional));
  // The saved slot is now only an identity. ASan must see no access to the
  // destroyed map when host completion drains the stack.
  stack.finalize(true);
  CHECK(stack.getUsedVars().empty());
}

TEST_CASE("An enclosing frame rollback skips a destroyed provisional map owner",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  Harness fixture;
  auto context = ExecutionContext::Builder().storage(fixture.slots).accounts(fixture.accounts)
    .contracts(fixture.contracts).evmContracts(fixture.evmContracts)
    .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(fixture.sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(fixture.options.getChainID())).txGasPrice(uint256_t(0)).build();
  ContractStack stack;
  size_t depth = 0;
  const Address provisional{bytes::hex("0x3000000000000000000000000000000000000004")};
  {
    MessageDispatcher::ContractStackFrame parent(stack, context, depth);
    {
      auto checkpoint = context.checkpoint();
      {
        MessageDispatcher::ContractStackFrame child(stack, context, depth);
        auto owner = std::make_unique<AliasProbe>(provisional, fixture.sender, fixture.options.getChainID());
        auto* map = &owner->values;
        auto* identity = owner.get();
        context.addContract(provisional, std::move(owner));
        SafeAliasRegistry::remember(*map, identity,
          [](SafeBase&, SafeAliasRegistry::Boundary) -> SafeAliasRegistry::Action { return [] {}; });
        stack.registerVariableUse(*map);
        REQUIRE(SafeAliasRegistry::contains(*map));
      }
      REQUIRE(stack.getUsedVars().size() == 1);
    }
    REQUIRE_FALSE(fixture.contracts.contains(provisional));
    REQUIRE_FALSE(stack.getUsedVars().front().live());
  }
  CHECK_FALSE(stack.rollbackFailed());
  CHECK(stack.getUsedVars().empty());
  stack.finalize(true);
}

TEST_CASE("An enclosing rollback does not finalize a replacement map at the same address",
          "[regression][native-map-root-undo]") {
  using namespace PersistentAliases;
  alignas(Map) unsigned char storage[sizeof(Map)];
  ContractStack stack;
  auto* original = ::new (static_cast<void*>(storage)) Map(Raw{{1, 7}});
  SafeAliasRegistry::remember(*original, nullptr,
    [](SafeBase&, SafeAliasRegistry::Boundary) -> SafeAliasRegistry::Action { return [] {}; });
  const uint64_t originalToken = SafeAliasRegistry::token(original);
  stack.registerVariableUse(*original);
  stack.rollbackFrameFrom(0);
  CHECK(originalToken != 0);
  CHECK(stack.getUsedVars().size() == 1);
  std::destroy_at(original);

  auto* replacement = ::new (static_cast<void*>(storage)) Map(Raw{{1, 17}});
  replacement->at(1) = 23;
  const uint64_t replacementToken = SafeAliasRegistry::token(replacement);
  CHECK(replacementToken != 0);
  CHECK(replacementToken != originalToken);
  stack.rollbackFrameFrom(0);
  CHECK(value(*replacement) == 23);
  CHECK(stack.getUsedVars().empty());
  std::destroy_at(replacement);
}

TEST_CASE("Real host reacquisition restores failures and simulations",
          "[regression][persistent-alias-positive]") {
  using namespace PersistentAliases;
  Harness fixture;REQUIRE_FALSE(fixture.invoke(0));fixture.requireValidCache();
  for(size_t repeat=0;repeat<4;++repeat) {
    fixture.probe->values.resetCounts();REQUIRE(fixture.invoke(4));
    REQUIRE(fixture.probe->values.reverts==1);REQUIRE(fixture.probe->current()==7);
    fixture.probe->values.resetCounts();REQUIRE_FALSE(fixture.invoke(9,true));
    REQUIRE(fixture.probe->values.reverts==1);REQUIRE(fixture.probe->current()==7);
  }
}

TEST_CASE("Copy and get are independent scalar values",
          "[regression][persistent-alias-positive]") {
  using namespace PersistentAliases;
  Map original(Raw{{1,7}});Map copied(original);auto extracted=original.get();
  REQUIRE(address(original)!=address(copied));copied.at(1)=13;copied.commit();extracted.at(1)=17;
  CHECK(value(original)==7);CHECK(value(copied)==13);CHECK(extracted.at(1)==17);
}

TEST_CASE("Map assignment preserves the destination undo journal and owner",
          "[regression][persistent-alias-diagnostic][persistent-alias]") {
  using namespace PersistentAliases;
  const auto outcome = GENERATE(ContractHost::Outcome::Success, ContractHost::Outcome::Failure,
                                ContractHost::Outcome::DiscardSimulation);
  DYNAMIC_SECTION("outcome=" << static_cast<int>(outcome)) {
    Harness fixture;
    REQUIRE_FALSE(fixture.invoke(0));
    auto& map = fixture.probe->values;
    map.resetCounts();
    const bool failure = outcome == ContractHost::Outcome::Failure;
    const bool success = outcome == ContractHost::Outcome::Success;
    CHECK(fixture.invoke(failure ? 14 : 13, !success && !failure) == failure);
    const Raw expected = success ? Raw{{2, 29}} : Raw{{1, 7}};
    CHECK(map.get() == expected);
    CHECK(map.commits == (success ? 1 : 0));
    CHECK(map.reverts == (success ? 0 : 1));

    if (!success) {
      // The next root registers a fresh mutable access after replacement invalidated the alias.
      REQUIRE(map.get() == expected);
      map.resetCounts();
      CHECK(fixture.invoke(4));
      CHECK(map.get() == expected);
      CHECK(map.reverts == 1);
    }
  }
}

TEST_CASE("Rollback leaves untouched nested map values in place beside an alias write",
          "[regression][persistent-alias-diagnostic][persistent-alias]") {
  using namespace PersistentAliases;
  const auto operation = GENERATE(uint64_t(11), uint64_t(12));
  DYNAMIC_SECTION("nested frame=" << (operation == 12)) {
    Harness fixture;
    REQUIRE_FALSE(fixture.invoke(0));
    REQUIRE_FALSE(fixture.invoke(10));
    NestedValue::assignments = 0;

    REQUIRE(fixture.invoke(operation));
    CHECK(fixture.probe->current() == 7);
    const auto& nested = std::as_const(fixture.probe->nested).at(1);
    CHECK(nested.values == std::vector<uint64_t>{3, 5});
    CHECK(NestedValue::assignments == 0);
  }
}

TEST_CASE("Rollback supports nested map values whose elements have no equality",
          "[regression][persistent-alias-diagnostic][persistent-alias]") {
  struct Value { uint64_t amount; };
  using Values = std::vector<Value>;
  using Raw = boost::unordered_flat_map<uint64_t, Values, SafeHash>;
  SafeUnorderedMap<uint64_t, Values> map(Raw{{1, Values{{7}}}});
  map.at(1).front().amount = 19;
  REQUIRE(std::as_const(map).at(1).front().amount == 19);
  map.revert();
  REQUIRE(std::as_const(map).at(1).size() == 1);
  CHECK(std::as_const(map).at(1).front().amount == 7);
}

TEST_CASE("Actual DB reload restores scalar data with an empty transient alias cache",
          "[regression][persistent-alias-positive]") {
  using namespace PersistentAliases;
  Harness fixture;REQUIRE_FALSE(fixture.invoke(7));REQUIRE(fixture.probe->current()==13);
  REQUIRE_FALSE(fixture.invoke(0));fixture.requireValidCache();
  DB db(fixture.root+"/scalar-dump");REQUIRE(db.putBatch(fixture.probe->dump()));
  REQUIRE(db.get(std::string("scalar"),fixture.probe->getNewPrefix("alias_")).size()==8);
  auto restored=std::make_unique<AliasProbe>(fixture.target,db);
  REQUIRE(restored->cached==nullptr);REQUIRE(restored->current()==13);
  fixture.probe=restored.get();fixture.contracts.at(fixture.target)=std::move(restored);
  // No saved pointer to the destroyed instance is read or dereferenced.
  REQUIRE(fixture.invoke(4));CHECK(fixture.probe->current()==13);
  REQUIRE_FALSE(fixture.invoke(9,true));CHECK(fixture.probe->current()==13);
  CHECK(fixture.probe->dumpedScalar()==13);
}
